//! Logto / OpenID Connect single sign-on.
//!
//! The WebUI acts as an OIDC confidential client ("Traditional Web" app in
//! Logto) using the authorization-code flow with PKCE. When `[auth.sso]` is
//! enabled, [`require_sso`] gates every page except the OIDC callback and the
//! two SSO entry points. A successful login is stored as an in-memory session
//! referenced by an HttpOnly cookie; no user data is persisted to SQLite.
//!
//! Identity tokens are fully validated: issuer, audience, expiry, nonce and
//! the ES384 (P-384) signature against the tenant's JWKS. The `roles` claim is
//! also read from the userinfo endpoint when available so that Logto role
//! assignments can be used for allow-listing.

use std::collections::HashMap;
use std::sync::RwLock;
use std::time::{Duration, Instant, SystemTime, UNIX_EPOCH};

use axum::extract::{Request, State};
use axum::http::StatusCode;
use axum::middleware::Next;
use axum::response::{IntoResponse, Redirect, Response};
use base64::engine::general_purpose::URL_SAFE_NO_PAD;
use base64::Engine as _;
use serde::{Deserialize, Serialize};
use serde_json::Value;
use url::Url;

use crate::context::WrappedState;
use crate::state::SsoConfig;

/// Cookie holding the opaque SSO session id.
pub const SESSION_COOKIE: &str = "hf3fs_sso";
/// Cookie holding the pending login flow (`state`, `nonce`, PKCE verifier and
/// the post-login redirect target) between the redirect to Logto and the
/// callback.
pub const PENDING_COOKIE: &str = "hf3fs_sso_pending";
/// Lifetime of the pending-login cookie in seconds.
pub const PENDING_COOKIE_TTL_SECS: u64 = 600;

/// How long a fetched OIDC discovery document is trusted.
const DISCOVERY_TTL: Duration = Duration::from_secs(3600);
/// How long a fetched JWKS is trusted. Signing keys are also re-fetched when a
/// token references an unknown key id.
const JWKS_TTL: Duration = Duration::from_secs(3600);
/// Minimum interval between two JWKS fetches, to avoid hammering the identity
/// provider when a token references an unknown key id.
const JWKS_MIN_REFRESH_INTERVAL: Duration = Duration::from_secs(5);
/// Clock skew tolerated when validating token timestamps.
const CLOCK_SKEW_SECS: i64 = 120;
/// How long a successfully introspected bearer token is trusted.
const BEARER_CACHE_TTL: Duration = Duration::from_secs(60);
/// Upper bound on the bearer-token validation cache.
const BEARER_CACHE_MAX: usize = 4096;

// ---------------------------------------------------------------------------
// Errors
// ---------------------------------------------------------------------------

/// Error raised while starting or completing an SSO login.
///
/// `detail` is for the server log; `public` may be shown to the user. Access
/// denials use [`SsoError::denied`] so the handler can answer with `403`.
#[derive(Debug)]
pub struct SsoError {
    pub detail: String,
    pub public: String,
    pub denied: bool,
    pub unauthorized: bool,
}

impl SsoError {
    fn internal(detail: impl Into<String>) -> Self {
        Self {
            detail: detail.into(),
            public: "Sign-in failed. Please try again or contact the administrator.".to_string(),
            denied: false,
            unauthorized: false,
        }
    }

    fn denied(public: impl Into<String>) -> Self {
        let public = public.into();
        Self {
            detail: format!("access denied: {public}"),
            public,
            denied: true,
            unauthorized: false,
        }
    }

    fn unauthorized(public: impl Into<String>) -> Self {
        let public = public.into();
        Self {
            detail: format!("unauthorized: {public}"),
            public,
            denied: false,
            unauthorized: true,
        }
    }
}

impl std::fmt::Display for SsoError {
    fn fmt(&self, f: &mut std::fmt::Formatter<'_>) -> std::fmt::Result {
        f.write_str(&self.detail)
    }
}

// ---------------------------------------------------------------------------
// Runtime
// ---------------------------------------------------------------------------

/// Shared SSO state: validated configuration, cached discovery/JWKS documents
/// and the in-memory session table.
pub struct SsoRuntime {
    cfg: Option<SsoConfig>,
    http: reqwest::Client,
    discovery: RwLock<Option<CacheEntry<Discovery>>>,
    jwks: RwLock<Option<CacheEntry<Vec<Jwk>>>>,
    sessions: RwLock<HashMap<String, SsoSession>>,
    /// Cached results of bearer-token introspection, keyed by token hash.
    bearer_cache: RwLock<HashMap<String, BearerCacheEntry>>,
}

struct CacheEntry<T> {
    fetched_at: Instant,
    value: T,
}

impl SsoRuntime {
    /// Build the runtime from the `[auth.sso]` config section.
    ///
    /// Returns `Ok` with SSO disabled when the section is missing or
    /// `enabled = false`. Incomplete or invalid settings are an error: a typo
    /// must not silently leave the WebUI ungated.
    pub fn new(cfg: Option<SsoConfig>) -> Result<Self, String> {
        let mut cfg = match cfg {
            Some(cfg) if cfg.enabled => Some(cfg),
            _ => None,
        };

        if let Some(cfg) = cfg.as_mut() {
            // The secret may be supplied through the environment so it does
            // not have to be stored in config.toml.
            if let Ok(secret) = std::env::var("HF3FS_WEBUI_SSO_CLIENT_SECRET") {
                if !secret.trim().is_empty() {
                    cfg.client_secret = secret;
                }
            }

            let mut missing = Vec::new();
            if cfg.issuer.trim().is_empty() {
                missing.push("issuer");
            }
            if cfg.client_id.trim().is_empty() {
                missing.push("client_id");
            }
            if cfg.client_secret.trim().is_empty() {
                missing.push("client_secret (or HF3FS_WEBUI_SSO_CLIENT_SECRET)");
            }
            if cfg.redirect_uri.trim().is_empty() {
                missing.push("redirect_uri");
            }
            if !missing.is_empty() {
                return Err(format!("missing required field(s): {}", missing.join(", ")));
            }

            let redirect = Url::parse(cfg.redirect_uri.trim())
                .map_err(|err| format!("invalid redirect_uri: {err}"))?;
            if redirect.scheme() != "http" && redirect.scheme() != "https" {
                return Err("redirect_uri must be an absolute http(s) URL".to_string());
            }
            if redirect.scheme() == "http" && cfg.cookie_secure {
                return Err(
                    "redirect_uri uses http but cookie_secure is true; the session cookie would \
                     never be sent back"
                        .to_string(),
                );
            }
            if redirect.scheme() == "https" && !cfg.cookie_secure {
                eprintln!(
                    "[WARN] [auth.sso] redirect_uri uses https but cookie_secure = false; \
                     the SSO session cookie will not be marked Secure"
                );
            }

            cfg.issuer = cfg.issuer.trim_end_matches('/').to_string();
            if cfg.scopes.is_empty() {
                cfg.scopes = vec![
                    "openid".to_string(),
                    "profile".to_string(),
                    "email".to_string(),
                    "roles".to_string(),
                ];
            }
            if cfg.session_ttl_secs == 0 {
                cfg.session_ttl_secs = 12 * 60 * 60;
            }
        }

        let http = reqwest::Client::builder()
            .timeout(Duration::from_secs(15))
            .build()
            .map_err(|err| format!("failed to build SSO HTTP client: {err}"))?;

        Ok(Self {
            cfg,
            http,
            discovery: RwLock::new(None),
            jwks: RwLock::new(None),
            sessions: RwLock::new(HashMap::new()),
            bearer_cache: RwLock::new(HashMap::new()),
        })
    }

    /// Whether the SSO gate is active.
    pub fn enabled(&self) -> bool {
        self.cfg.is_some()
    }

    /// Whether the session cookie should carry the `Secure` attribute.
    pub fn secure_cookie(&self) -> bool {
        self.cfg
            .as_ref()
            .map(|cfg| cfg.cookie_secure)
            .unwrap_or(false)
    }

    /// Whether `Authorization: Bearer` access tokens are accepted.
    pub fn bearer_enabled(&self) -> bool {
        self.cfg
            .as_ref()
            .map(|cfg| cfg.bearer_auth)
            .unwrap_or(false)
    }

    /// Configured SSO session lifetime.
    pub fn session_ttl_secs(&self) -> u64 {
        self.cfg
            .as_ref()
            .map(|cfg| cfg.session_ttl_secs)
            .unwrap_or(12 * 60 * 60)
    }

    /// Check that `redirect_uri` and `base_path` agree, so the callback the
    /// identity provider redirects to is actually served by this deployment.
    pub fn validate_deployment(&self, base_path: &str) -> Result<(), String> {
        let Some(cfg) = self.cfg.as_ref() else {
            return Ok(());
        };
        let redirect = Url::parse(cfg.redirect_uri.trim())
            .map_err(|err| format!("invalid redirect_uri: {err}"))?;
        let expected = format!("{base_path}/callback");
        if redirect.path() != expected {
            return Err(format!(
                "[auth.sso].redirect_uri path '{}' does not match this deployment's callback \
                 path '{expected}' (base-path = {base_path:?})",
                redirect.path()
            ));
        }
        Ok(())
    }

    // -- Session table ------------------------------------------------------

    /// Store a freshly authenticated session and return its opaque id.
    ///
    /// Older sessions of the same user and expired sessions are removed, and
    /// the table is capped so an authenticated user cannot grow it without
    /// bound.
    pub fn create_session(&self, mut session: SsoSession) -> String {
        const MAX_SESSIONS: usize = 4096;

        let ttl = Duration::from_secs(self.session_ttl_secs().max(60));
        let now = Instant::now();
        session.issued_at = now;
        session.expires_at = now + ttl;
        let sid = random_token(32);

        let mut sessions = self.sessions.write().unwrap();
        sessions.retain(|_, entry| entry.expires_at > now && entry.sub != session.sub);
        if sessions.len() >= MAX_SESSIONS {
            if let Some(oldest) = sessions
                .iter()
                .min_by_key(|(_, entry)| entry.issued_at)
                .map(|(sid, _)| sid.clone())
            {
                sessions.remove(&oldest);
            }
        }
        sessions.insert(sid.clone(), session);
        sid
    }

    /// Look up a session by id. Expired sessions are dropped.
    pub fn get_session(&self, sid: &str) -> Option<SsoSession> {
        let now = Instant::now();
        if let Some(session) = self.sessions.read().unwrap().get(sid) {
            if session.expires_at > now {
                return Some(session.clone());
            }
        }
        self.sessions.write().unwrap().remove(sid);
        None
    }

    /// Drop a session (sign-out).
    pub fn remove_session(&self, sid: &str) {
        self.sessions.write().unwrap().remove(sid);
    }

    // -- Login flow ---------------------------------------------------------

    /// Begin a login: generate `state`, `nonce` and a PKCE verifier and return
    /// the authorization URL plus the values that must round-trip through the
    /// pending-login cookie.
    pub async fn begin_login(&self, return_to: &str) -> Result<(String, PendingLogin), SsoError> {
        let cfg = self
            .cfg
            .as_ref()
            .ok_or_else(|| SsoError::internal("SSO is not enabled"))?;
        let discovery = self.discovery().await?;

        let state = random_token(32);
        let nonce = random_token(24);
        let verifier = random_token(32);
        let challenge = pkce_challenge(&verifier);

        let mut url = Url::parse(&discovery.authorization_endpoint)
            .map_err(|err| SsoError::internal(format!("invalid authorization_endpoint: {err}")))?;
        {
            let mut query = url.query_pairs_mut();
            query.append_pair("client_id", &cfg.client_id);
            query.append_pair("response_type", "code");
            query.append_pair("redirect_uri", &cfg.redirect_uri);
            query.append_pair("scope", &cfg.scopes.join(" "));
            query.append_pair("state", &state);
            query.append_pair("nonce", &nonce);
            query.append_pair("code_challenge", &challenge);
            query.append_pair("code_challenge_method", "S256");
        }

        Ok((
            url.into(),
            PendingLogin {
                state,
                nonce,
                verifier,
                return_to: return_to.to_string(),
            },
        ))
    }

    /// Finish a login: exchange the authorization code, validate the ID token
    /// and enforce the optional allow-list / role requirements.
    pub async fn complete_login(
        &self,
        code: &str,
        pending: &PendingLogin,
    ) -> Result<SsoSession, SsoError> {
        let cfg = self
            .cfg
            .as_ref()
            .ok_or_else(|| SsoError::internal("SSO is not enabled"))?;
        let discovery = self.discovery().await?;

        let response = self
            .http
            .post(&discovery.token_endpoint)
            .basic_auth(&cfg.client_id, Some(&cfg.client_secret))
            .form(&[
                ("grant_type", "authorization_code"),
                ("code", code),
                ("redirect_uri", cfg.redirect_uri.as_str()),
                ("client_id", cfg.client_id.as_str()),
                ("code_verifier", pending.verifier.as_str()),
            ])
            .send()
            .await
            .map_err(|err| SsoError::internal(format!("token request failed: {err}")))?;

        let status = response.status();
        let body = response
            .text()
            .await
            .map_err(|err| SsoError::internal(format!("failed to read token response: {err}")))?;
        if !status.is_success() {
            return Err(SsoError::internal(format!(
                "token endpoint returned HTTP {status}: {}",
                truncate(&body, 400)
            )));
        }
        let token: TokenResponse = serde_json::from_str(&body)
            .map_err(|err| SsoError::internal(format!("invalid token response: {err}")))?;
        let id_token = token
            .id_token
            .as_deref()
            .ok_or_else(|| SsoError::internal("token response has no id_token"))?;
        let claims = self
            .verify_id_token(&discovery, id_token, &pending.nonce)
            .await?;

        let sub = claims
            .sub
            .clone()
            .ok_or_else(|| SsoError::internal("ID token has no sub claim"))?;

        // userinfo is advisory: the ID token already carries the identity.
        // Roles are only guaranteed there when the `roles` scope is granted,
        // so a failure is logged instead of failing the whole login. As
        // required by OIDC Core 5.3.2, userinfo is only used when it belongs
        // to the same subject as the ID token.
        let userinfo = match token.access_token.as_deref() {
            Some(access_token) => match self.fetch_userinfo(&discovery, access_token).await {
                Ok(info) if info.sub.as_deref() == Some(sub.as_str()) => Some(info),
                Ok(_) => {
                    eprintln!(
                        "[WARN] SSO userinfo sub does not match the ID token sub; ignoring it"
                    );
                    None
                }
                Err(err) => {
                    eprintln!("[WARN] SSO userinfo request failed: {err}");
                    None
                }
            },
            None => None,
        };
        let email = claims
            .email
            .clone()
            .or_else(|| userinfo.as_ref().and_then(|info| info.email.clone()));
        let username = claims
            .preferred_username
            .clone()
            .or_else(|| claims.username.clone())
            .or_else(|| {
                userinfo.as_ref().and_then(|info| {
                    info.preferred_username
                        .clone()
                        .or_else(|| info.username.clone())
                })
            });
        let name = claims
            .name
            .clone()
            .or_else(|| userinfo.as_ref().and_then(|info| info.name.clone()));

        let mut roles = parse_roles(&claims.roles);
        if let Some(info) = userinfo.as_ref() {
            for role in parse_roles(&info.roles) {
                if !roles.iter().any(|known| known.eq_ignore_ascii_case(&role)) {
                    roles.push(role);
                }
            }
        }

        self.enforce_access(&sub, email.as_deref(), username.as_deref(), &roles)?;

        Ok(SsoSession {
            sub,
            email,
            username,
            name,
            id_token: id_token.to_string(),
            issued_at: Instant::now(),
            expires_at: Instant::now(),
        })
    }

    /// Enforce the optional `allowed_users` and `required_roles` policy for an
    /// authenticated identity.
    fn enforce_access(
        &self,
        sub: &str,
        email: Option<&str>,
        username: Option<&str>,
        roles: &[String],
    ) -> Result<(), SsoError> {
        let Some(cfg) = self.cfg.as_ref() else {
            return Ok(());
        };

        if !cfg.allowed_users.is_empty()
            && !cfg
                .allowed_users
                .iter()
                .any(|entry| identity_matches(entry, sub, email, username))
        {
            let who = email.or(username).unwrap_or(sub);
            return Err(SsoError::denied(format!(
                "The account \"{who}\" is not allowed to access this 3FS WebUI. \
                 Ask the administrator to grant access in Logto."
            )));
        }

        if !cfg.required_roles.is_empty()
            && !roles.iter().any(|role| {
                cfg.required_roles
                    .iter()
                    .any(|req| req.eq_ignore_ascii_case(role))
            })
        {
            let who = email.or(username).unwrap_or(sub);
            return Err(SsoError::denied(format!(
                "The account \"{who}\" does not have the role required to access this 3FS WebUI \
                 (one of: {}).",
                cfg.required_roles.join(", ")
            )));
        }
        Ok(())
    }

    /// Validate an `Authorization: Bearer` credential and resolve its identity.
    ///
    /// The credential may be either a Logto **personal access token**
    /// (`pat_...`, exchanged server-side for an access token with this
    /// application's credentials) or an **access token** obtained from such an
    /// exchange. Opaque access tokens are introspected; structured JWT access
    /// tokens cannot be introspected (Logto answers `unsupported_token_type`)
    /// and are validated locally against the tenant's JWKS. Results are cached
    /// briefly so repeated API calls do not hit the identity provider. No
    /// browser session is created.
    pub async fn authenticate_bearer(&self, token: &str) -> Result<(), SsoError> {
        let cfg = self
            .cfg
            .as_ref()
            .ok_or_else(|| SsoError::internal("SSO is not enabled"))?;
        if !cfg.bearer_auth {
            return Err(SsoError::unauthorized(
                "Bearer-token authentication is not enabled.",
            ));
        }

        // API clients may present their personal access token directly, or an
        // access token obtained from exchanging it.
        let is_pat = token.starts_with("pat_");
        let cache_key = if is_pat {
            format!("pat:{}", token_cache_key(token))
        } else {
            token_cache_key(token)
        };
        if let Some(entry) = self.bearer_cache.read().unwrap().get(&cache_key) {
            if entry.expires_at > Instant::now() {
                return Ok(());
            }
        }

        let discovery = self.discovery().await?;
        let now = SystemTime::now()
            .duration_since(UNIX_EPOCH)
            .map(|since| since.as_secs() as i64)
            .unwrap_or(0);

        // `token_info` describes the user; `userinfo_token` is the credential
        // accepted by the userinfo endpoint (the exchanged access token for a
        // PAT, the presented token otherwise).
        let (token_info, userinfo_token) = if is_pat {
            let access_token = self.exchange_pat(token, &discovery).await?;
            let introspection = self.introspect_bearer(&access_token, &discovery).await?;
            let info = BearerTokenInfo {
                sub: introspection
                    .sub
                    .clone()
                    .filter(|sub| !sub.is_empty())
                    .ok_or_else(|| {
                        SsoError::unauthorized(
                            "The personal access token does not represent a user.",
                        )
                    })?,
                exp: introspection.exp,
                scope: introspection.scope.clone(),
                username: introspection.username.clone(),
            };
            (info, access_token)
        } else if looks_like_jwt(token) {
            let claims = self.verify_bearer_jwt(token, now).await?;
            let info = BearerTokenInfo {
                sub: claims
                    .sub
                    .clone()
                    .filter(|sub| !sub.is_empty())
                    .ok_or_else(|| {
                        SsoError::unauthorized("The bearer access token does not represent a user.")
                    })?,
                exp: claims.exp,
                scope: claims.scope.clone(),
                username: claims
                    .preferred_username
                    .clone()
                    .or_else(|| claims.username.clone()),
            };
            (info, token.to_string())
        } else {
            let introspection = self.introspect_bearer(token, &discovery).await?;
            let info = BearerTokenInfo {
                sub: introspection
                    .sub
                    .clone()
                    .filter(|sub| !sub.is_empty())
                    .ok_or_else(|| {
                        SsoError::unauthorized("The bearer access token does not represent a user.")
                    })?,
                exp: introspection.exp,
                scope: introspection.scope.clone(),
                username: introspection.username.clone(),
            };
            (info, token.to_string())
        };

        let missing = missing_scopes(token_info.scope.as_deref(), &cfg.bearer_required_scopes);
        if !missing.is_empty() {
            return Err(SsoError::denied(format!(
                "The bearer access token is missing required scope(s): {}.",
                missing.join(", ")
            )));
        }

        // Profile claims and roles are advisory; they are only used when the
        // userinfo subject matches the token subject. Opaque tokens exchanged
        // with `openid profile email roles` resolve fully; JWT API tokens
        // usually only reveal their `sub`.
        let userinfo = self
            .fetch_userinfo(&discovery, &userinfo_token)
            .await
            .ok()
            .filter(|info| info.sub.as_deref() == Some(token_info.sub.as_str()));
        let email = userinfo.as_ref().and_then(|info| info.email.clone());
        let username = userinfo
            .as_ref()
            .and_then(|info| {
                info.preferred_username
                    .clone()
                    .or_else(|| info.username.clone())
            })
            .or_else(|| token_info.username.clone());
        let roles = userinfo
            .as_ref()
            .map(|info| parse_roles(&info.roles))
            .unwrap_or_default();

        self.enforce_access(
            &token_info.sub,
            email.as_deref(),
            username.as_deref(),
            &roles,
        )?;

        // Cache for at most one minute and never past the token's own expiry.
        let remaining = token_info
            .exp
            .map(|exp| (exp - now).max(0) as u64)
            .unwrap_or(u64::MAX);
        let ttl = Duration::from_secs(BEARER_CACHE_TTL.as_secs().min(remaining.max(5)));
        let mut cache = self.bearer_cache.write().unwrap();
        cache.retain(|_, entry| entry.expires_at > Instant::now());
        if cache.len() >= BEARER_CACHE_MAX {
            if let Some(oldest) = cache
                .iter()
                .min_by_key(|(_, entry)| entry.expires_at)
                .map(|(key, _)| key.clone())
            {
                cache.remove(&oldest);
            }
        }
        cache.insert(
            cache_key,
            BearerCacheEntry {
                expires_at: Instant::now() + ttl,
            },
        );
        Ok(())
    }

    /// Exchange a Logto personal access token for an access token using this
    /// application's credentials. The PAT itself is never logged or stored.
    async fn exchange_pat(&self, pat: &str, discovery: &Discovery) -> Result<String, SsoError> {
        let cfg = self
            .cfg
            .as_ref()
            .ok_or_else(|| SsoError::internal("SSO is not enabled"))?;
        let scope = cfg.scopes.join(" ");
        let response = self
            .http
            .post(&discovery.token_endpoint)
            .basic_auth(&cfg.client_id, Some(&cfg.client_secret))
            .form(&[
                (
                    "grant_type",
                    "urn:ietf:params:oauth:grant-type:token-exchange",
                ),
                ("subject_token", pat),
                (
                    "subject_token_type",
                    "urn:logto:token-type:personal_access_token",
                ),
                ("scope", scope.as_str()),
            ])
            .send()
            .await
            .map_err(|err| SsoError::internal(format!("PAT token exchange failed: {err}")))?;
        let status = response.status();
        let body = response.text().await.map_err(|err| {
            SsoError::internal(format!("failed to read PAT exchange response: {err}"))
        })?;
        if !status.is_success() {
            if status.is_client_error() {
                eprintln!(
                    "[WARN] PAT token exchange rejected (HTTP {status}): {}",
                    truncate(&body, 400)
                );
                return Err(SsoError::unauthorized(
                    "The personal access token is invalid or has expired.",
                ));
            }
            return Err(SsoError::internal(format!(
                "PAT token exchange returned HTTP {status}: {}",
                truncate(&body, 300)
            )));
        }
        let token: TokenResponse = serde_json::from_str(&body)
            .map_err(|err| SsoError::internal(format!("invalid PAT exchange response: {err}")))?;
        token
            .access_token
            .ok_or_else(|| SsoError::internal("PAT exchange returned no access_token"))
    }

    /// Validate a structured (JWT) Logto access token locally.
    async fn verify_bearer_jwt(&self, token: &str, now: i64) -> Result<JwtClaims, SsoError> {
        let cfg = self
            .cfg
            .as_ref()
            .ok_or_else(|| SsoError::internal("SSO is not enabled"))?;
        let parsed = split_jwt(token)
            .map_err(|_| SsoError::unauthorized("The bearer access token is malformed."))?;
        if parsed.header.alg != "ES384" {
            return Err(SsoError::unauthorized(format!(
                "Unsupported bearer token signing algorithm '{}'.",
                parsed.header.alg
            )));
        }
        self.verify_token_signature(&parsed)
            .await
            .map_err(|_| SsoError::unauthorized("The bearer access token signature is invalid."))?;

        {
            let claims = &parsed.claims;
            let issuer = claims.iss.as_deref().ok_or_else(|| {
                SsoError::unauthorized("The bearer access token has no iss claim.")
            })?;
            if issuer.trim_end_matches('/') != cfg.issuer.trim_end_matches('/') {
                return Err(SsoError::unauthorized(
                    "The bearer access token was issued by a different identity provider.",
                ));
            }
            let exp = claims.exp.ok_or_else(|| {
                SsoError::unauthorized("The bearer access token has no exp claim.")
            })?;
            if exp + CLOCK_SKEW_SECS < now {
                return Err(SsoError::unauthorized(
                    "The bearer access token has expired.",
                ));
            }
            if let Some(iat) = claims.iat {
                if iat - CLOCK_SKEW_SECS > now {
                    return Err(SsoError::unauthorized(
                        "The bearer access token was issued in the future.",
                    ));
                }
            }
            // PAT exchange is performed with this application's credentials, so
            // a token minted for another client must not be accepted.
            match claims.client_id.as_deref() {
                Some(client) if client == cfg.client_id => {}
                Some(_) => {
                    return Err(SsoError::unauthorized(
                        "The bearer access token was issued to a different application.",
                    ))
                }
                None => {
                    return Err(SsoError::unauthorized(
                        "The bearer access token has no client_id claim.",
                    ))
                }
            }
            if !cfg.bearer_audience.is_empty() {
                let expected = cfg.bearer_audience.as_str();
                let audience_ok = match &claims.aud {
                    Some(Value::String(aud)) => aud == expected,
                    Some(Value::Array(auds)) => {
                        auds.iter().any(|aud| aud.as_str() == Some(expected))
                    }
                    _ => false,
                };
                if !audience_ok {
                    return Err(SsoError::unauthorized(
                        "The bearer access token audience does not match \
                         [auth.sso].bearer_audience.",
                    ));
                }
            }
            if claims.sub.as_deref().unwrap_or("").is_empty() {
                return Err(SsoError::unauthorized(
                    "The bearer access token does not represent a user.",
                ));
            }
        }
        Ok(parsed.claims)
    }

    /// Introspect an opaque Logto access token.
    async fn introspect_bearer(
        &self,
        token: &str,
        discovery: &Discovery,
    ) -> Result<IntrospectionResponse, SsoError> {
        let cfg = self
            .cfg
            .as_ref()
            .ok_or_else(|| SsoError::internal("SSO is not enabled"))?;
        let endpoint = discovery.introspection_endpoint.as_deref().ok_or_else(|| {
            SsoError::internal("OIDC discovery document has no introspection_endpoint")
        })?;

        let response = self
            .http
            .post(endpoint)
            .basic_auth(&cfg.client_id, Some(&cfg.client_secret))
            .form(&[("token", token), ("token_type_hint", "access_token")])
            .send()
            .await
            .map_err(|err| SsoError::internal(format!("token introspection failed: {err}")))?;
        let status = response.status();
        let body = response.text().await.map_err(|err| {
            SsoError::internal(format!("failed to read introspection response: {err}"))
        })?;
        if !status.is_success() {
            return Err(SsoError::internal(format!(
                "introspection endpoint returned HTTP {status}: {}",
                truncate(&body, 300)
            )));
        }
        let introspection: IntrospectionResponse = serde_json::from_str(&body)
            .map_err(|err| SsoError::internal(format!("invalid introspection response: {err}")))?;

        if !introspection.active {
            return Err(SsoError::unauthorized(
                "The bearer access token is invalid or has expired.",
            ));
        }
        if let Some(issuer) = introspection.iss.as_deref() {
            if issuer.trim_end_matches('/') != cfg.issuer.trim_end_matches('/') {
                return Err(SsoError::unauthorized(
                    "The bearer access token was issued by a different identity provider.",
                ));
            }
        }
        let now = SystemTime::now()
            .duration_since(UNIX_EPOCH)
            .map(|since| since.as_secs() as i64)
            .unwrap_or(0);
        if let Some(exp) = introspection.exp {
            if exp + CLOCK_SKEW_SECS < now {
                return Err(SsoError::unauthorized(
                    "The bearer access token has expired.",
                ));
            }
        }
        if let Some(client) = introspection.client_id.as_deref() {
            if client != cfg.client_id {
                return Err(SsoError::unauthorized(
                    "The bearer access token was issued to a different application.",
                ));
            }
        }
        if !cfg.bearer_audience.is_empty() {
            let expected = cfg.bearer_audience.as_str();
            let audience_ok = match &introspection.aud {
                Some(Value::String(aud)) => aud == expected,
                Some(Value::Array(auds)) => auds.iter().any(|aud| aud.as_str() == Some(expected)),
                _ => false,
            };
            if !audience_ok {
                return Err(SsoError::unauthorized(
                    "The bearer access token audience does not match \
                     [auth.sso].bearer_audience.",
                ));
            }
        }
        Ok(introspection)
    }

    /// Logto end-session URL for RP-initiated logout, when the tenant exposes
    /// one and a post-logout redirect URI is configured.
    pub async fn logout_url(&self, session: &SsoSession) -> Option<String> {
        let cfg = self.cfg.as_ref()?;
        if cfg.post_logout_redirect_uri.trim().is_empty() || session.id_token.is_empty() {
            return None;
        }
        let discovery = self.discovery().await.ok()?;
        let endpoint = discovery.end_session_endpoint.as_ref()?;
        let mut url = Url::parse(endpoint).ok()?;
        {
            let mut query = url.query_pairs_mut();
            query.append_pair("client_id", &cfg.client_id);
            query.append_pair("id_token_hint", &session.id_token);
            query.append_pair("post_logout_redirect_uri", &cfg.post_logout_redirect_uri);
        }
        Some(url.into())
    }

    // -- OIDC helpers -------------------------------------------------------

    /// Fetch (and cache) the OpenID Connect discovery document.
    async fn discovery(&self) -> Result<Discovery, SsoError> {
        if let Some(entry) = self.discovery.read().unwrap().as_ref() {
            if entry.fetched_at.elapsed() < DISCOVERY_TTL {
                return Ok(entry.value.clone());
            }
        }

        let cfg = self
            .cfg
            .as_ref()
            .ok_or_else(|| SsoError::internal("SSO is not enabled"))?;
        let url = format!(
            "{}/.well-known/openid-configuration",
            cfg.issuer.trim_end_matches('/')
        );
        let response =
            self.http.get(&url).send().await.map_err(|err| {
                SsoError::internal(format!("OIDC discovery request failed: {err}"))
            })?;
        let status = response.status();
        let body = response.text().await.map_err(|err| {
            SsoError::internal(format!("failed to read discovery document: {err}"))
        })?;
        if !status.is_success() {
            return Err(SsoError::internal(format!(
                "OIDC discovery returned HTTP {status}: {}",
                truncate(&body, 300)
            )));
        }
        let discovery: Discovery = serde_json::from_str(&body)
            .map_err(|err| SsoError::internal(format!("invalid OIDC discovery document: {err}")))?;
        if discovery.issuer.trim_end_matches('/') != cfg.issuer.trim_end_matches('/') {
            return Err(SsoError::internal(format!(
                "OIDC discovery issuer mismatch: '{}' != configured '{}'",
                discovery.issuer, cfg.issuer
            )));
        }

        *self.discovery.write().unwrap() = Some(CacheEntry {
            fetched_at: Instant::now(),
            value: discovery.clone(),
        });
        Ok(discovery)
    }

    /// Validate an ID token and return its claims.
    async fn verify_id_token(
        &self,
        discovery: &Discovery,
        token: &str,
        expected_nonce: &str,
    ) -> Result<JwtClaims, SsoError> {
        let _ = discovery;
        let cfg = self
            .cfg
            .as_ref()
            .ok_or_else(|| SsoError::internal("SSO is not enabled"))?;
        let parsed = split_jwt(token)?;
        if parsed.header.alg != "ES384" {
            return Err(SsoError::internal(format!(
                "unsupported ID token signing algorithm '{}'",
                parsed.header.alg
            )));
        }
        parsed.claims.validate(cfg, expected_nonce)?;
        self.verify_token_signature(&parsed).await?;
        Ok(parsed.claims)
    }

    /// Verify the ES384 signature of a parsed JWT. When the tenant has rotated
    /// its signing keys between two JWKS fetches, the cache is dropped and the
    /// verification retried once.
    async fn verify_token_signature(&self, parsed: &ParsedJwt) -> Result<(), SsoError> {
        let signing_input = parsed.signing_input.as_bytes();
        let mut key = self.find_jwk(parsed.header.kid.as_deref()).await?;
        if verify_signature(&key, signing_input, &parsed.signature).is_ok() {
            return Ok(());
        }
        *self.jwks.write().unwrap() = None;
        key = self.find_jwk(parsed.header.kid.as_deref()).await?;
        verify_signature(&key, signing_input, &parsed.signature)
            .map_err(|_| SsoError::internal("token signature verification failed"))
    }

    /// Find the P-384 signing key for `kid`, refreshing the JWKS at most once
    /// per [`JWKS_MIN_REFRESH_INTERVAL`] when it is missing from the cache.
    async fn find_jwk(&self, kid: Option<&str>) -> Result<Jwk, SsoError> {
        let cached = self
            .jwks
            .read()
            .unwrap()
            .as_ref()
            .map(|entry| (entry.fetched_at, entry.value.clone()));
        if let Some((fetched_at, keys)) = cached {
            if fetched_at.elapsed() < JWKS_TTL {
                if let Some(key) = keys.iter().find(|key| key.matches_kid(kid)) {
                    return Ok(key.clone());
                }
            }
            if fetched_at.elapsed() < JWKS_MIN_REFRESH_INTERVAL {
                return Err(SsoError::internal(format!(
                    "no signing key with kid {kid:?} in cached JWKS"
                )));
            }
        }

        let keys = self.fetch_jwks().await?;
        let found = keys.iter().find(|key| key.matches_kid(kid)).cloned();
        *self.jwks.write().unwrap() = Some(CacheEntry {
            fetched_at: Instant::now(),
            value: keys,
        });
        found.ok_or_else(|| SsoError::internal(format!("no signing key with kid {kid:?} in JWKS")))
    }

    async fn fetch_jwks(&self) -> Result<Vec<Jwk>, SsoError> {
        let discovery = self.discovery().await?;
        let response = self
            .http
            .get(&discovery.jwks_uri)
            .send()
            .await
            .map_err(|err| SsoError::internal(format!("JWKS request failed: {err}")))?;
        let status = response.status();
        let body = response
            .text()
            .await
            .map_err(|err| SsoError::internal(format!("failed to read JWKS: {err}")))?;
        if !status.is_success() {
            return Err(SsoError::internal(format!(
                "JWKS endpoint returned HTTP {status}: {}",
                truncate(&body, 300)
            )));
        }
        let jwks: JwksResponse = serde_json::from_str(&body)
            .map_err(|err| SsoError::internal(format!("invalid JWKS document: {err}")))?;
        Ok(jwks.keys)
    }

    async fn fetch_userinfo(
        &self,
        discovery: &Discovery,
        access_token: &str,
    ) -> Result<JwtClaims, SsoError> {
        let response = self
            .http
            .get(&discovery.userinfo_endpoint)
            .bearer_auth(access_token)
            .send()
            .await
            .map_err(|err| SsoError::internal(format!("userinfo request failed: {err}")))?;
        let status = response.status();
        let body = response
            .text()
            .await
            .map_err(|err| SsoError::internal(format!("failed to read userinfo: {err}")))?;
        if !status.is_success() {
            return Err(SsoError::internal(format!(
                "userinfo endpoint returned HTTP {status}: {}",
                truncate(&body, 300)
            )));
        }
        serde_json::from_str(&body)
            .map_err(|err| SsoError::internal(format!("invalid userinfo response: {err}")))
    }
}

// ---------------------------------------------------------------------------
// Session
// ---------------------------------------------------------------------------

/// An authenticated WebUI user.
#[derive(Debug, Clone)]
pub struct SsoSession {
    pub sub: String,
    pub email: Option<String>,
    pub username: Option<String>,
    pub name: Option<String>,
    /// Raw ID token, kept for RP-initiated logout (`id_token_hint`).
    pub id_token: String,
    pub issued_at: Instant,
    pub expires_at: Instant,
}

impl SsoSession {
    /// Human-readable identity for the topbar.
    pub fn display_name(&self) -> String {
        self.email
            .clone()
            .or_else(|| self.username.clone())
            .or_else(|| self.name.clone())
            .unwrap_or_else(|| self.sub.clone())
    }
}

/// Login state that round-trips through the pending-login cookie.
#[derive(Debug, Serialize, Deserialize)]
pub struct PendingLogin {
    state: String,
    nonce: String,
    verifier: String,
    return_to: String,
}

impl PendingLogin {
    /// URL-safe base64 encoding of the JSON representation, suitable for a
    /// cookie value.
    pub fn encode(&self) -> String {
        URL_SAFE_NO_PAD.encode(serde_json::to_vec(self).expect("pending login is serializable"))
    }

    /// Inverse of [`PendingLogin::encode`].
    pub fn decode(value: &str) -> Option<Self> {
        let bytes = URL_SAFE_NO_PAD.decode(value.as_bytes()).ok()?;
        serde_json::from_slice(&bytes).ok()
    }

    /// The validated post-login redirect target.
    pub fn return_to(&self) -> &str {
        &self.return_to
    }

    /// The `state` value that the identity provider must echo back.
    pub fn state(&self) -> &str {
        &self.state
    }
}

// ---------------------------------------------------------------------------
// OIDC wire types
// ---------------------------------------------------------------------------

#[derive(Debug, Clone, Deserialize)]
struct Discovery {
    issuer: String,
    authorization_endpoint: String,
    token_endpoint: String,
    userinfo_endpoint: String,
    jwks_uri: String,
    #[serde(default)]
    end_session_endpoint: Option<String>,
    #[serde(default)]
    introspection_endpoint: Option<String>,
}

struct BearerCacheEntry {
    expires_at: Instant,
}

/// Validated information extracted from a bearer access token.
struct BearerTokenInfo {
    sub: String,
    exp: Option<i64>,
    scope: Option<String>,
    username: Option<String>,
}

#[derive(Debug, Deserialize)]
struct IntrospectionResponse {
    #[serde(default)]
    active: bool,
    #[serde(default)]
    sub: Option<String>,
    #[serde(default)]
    iss: Option<String>,
    #[serde(default)]
    exp: Option<i64>,
    #[serde(default)]
    scope: Option<String>,
    #[serde(default)]
    username: Option<String>,
    #[serde(default)]
    client_id: Option<String>,
    #[serde(default)]
    aud: Option<Value>,
}

#[derive(Debug, Deserialize)]
struct TokenResponse {
    #[serde(default)]
    access_token: Option<String>,
    #[serde(default)]
    id_token: Option<String>,
}

#[derive(Debug, Deserialize)]
struct JwksResponse {
    keys: Vec<Jwk>,
}

#[derive(Debug, Clone, Deserialize)]
struct Jwk {
    #[serde(default)]
    kty: String,
    #[serde(default)]
    crv: String,
    #[serde(default)]
    kid: Option<String>,
    #[serde(default)]
    alg: Option<String>,
    #[serde(default)]
    x: Option<String>,
    #[serde(default)]
    y: Option<String>,
}

impl Jwk {
    fn is_p384(&self) -> bool {
        self.kty == "EC" && self.crv == "P-384"
    }

    /// Match by `kid`; a token without `kid` accepts any usable P-384 key.
    fn matches_kid(&self, kid: Option<&str>) -> bool {
        if !self.is_p384() {
            return false;
        }
        match kid {
            Some(kid) => self.kid.as_deref() == Some(kid),
            None => self
                .alg
                .as_deref()
                .map(|alg| alg == "ES384")
                .unwrap_or(true),
        }
    }

    /// Uncompressed SEC1 point (`0x04 || x || y`), as expected by `ring`.
    fn public_key_bytes(&self) -> Result<Vec<u8>, SsoError> {
        if !self.is_p384() {
            return Err(SsoError::internal(format!(
                "unsupported JWK key type kty={:?} crv={:?}",
                self.kty, self.crv
            )));
        }
        let decode = |part: Option<&str>, name: &str| -> Result<Vec<u8>, SsoError> {
            let raw = part.ok_or_else(|| {
                SsoError::internal(format!("P-384 JWK is missing the '{name}' coordinate"))
            })?;
            URL_SAFE_NO_PAD.decode(raw.as_bytes()).map_err(|err| {
                SsoError::internal(format!("invalid JWK '{name}' coordinate: {err}"))
            })
        };
        let x = decode(self.x.as_deref(), "x")?;
        let y = decode(self.y.as_deref(), "y")?;
        if x.len() != 48 || y.len() != 48 {
            return Err(SsoError::internal(
                "invalid P-384 JWK coordinate length".to_string(),
            ));
        }
        let mut key = Vec::with_capacity(97);
        key.push(0x04);
        key.extend_from_slice(&x);
        key.extend_from_slice(&y);
        Ok(key)
    }
}

#[derive(Debug, Deserialize)]
struct JwtHeader {
    #[serde(default)]
    alg: String,
    #[serde(default)]
    kid: Option<String>,
}

/// Claims used by both the ID token and the userinfo response.
#[derive(Debug, Deserialize)]
struct JwtClaims {
    #[serde(default)]
    iss: Option<String>,
    #[serde(default)]
    aud: Option<Value>,
    #[serde(default)]
    sub: Option<String>,
    #[serde(default)]
    email: Option<String>,
    #[serde(default)]
    preferred_username: Option<String>,
    #[serde(default)]
    username: Option<String>,
    #[serde(default)]
    name: Option<String>,
    #[serde(default)]
    roles: Option<Value>,
    #[serde(default)]
    scope: Option<String>,
    #[serde(default)]
    client_id: Option<String>,
    #[serde(default)]
    nonce: Option<String>,
    #[serde(default)]
    exp: Option<i64>,
    #[serde(default)]
    iat: Option<i64>,
}

impl JwtClaims {
    fn validate(&self, cfg: &SsoConfig, expected_nonce: &str) -> Result<(), SsoError> {
        let issuer = self
            .iss
            .as_deref()
            .ok_or_else(|| SsoError::internal("ID token has no iss claim"))?;
        if issuer.trim_end_matches('/') != cfg.issuer.trim_end_matches('/') {
            return Err(SsoError::internal(format!(
                "ID token issuer mismatch: '{issuer}' != '{}'",
                cfg.issuer
            )));
        }

        let audience_ok = match &self.aud {
            Some(Value::String(aud)) => aud == &cfg.client_id,
            Some(Value::Array(auds)) => auds
                .iter()
                .any(|aud| aud.as_str() == Some(cfg.client_id.as_str())),
            _ => false,
        };
        if !audience_ok {
            return Err(SsoError::internal(
                "ID token audience does not match client_id",
            ));
        }

        let now = SystemTime::now()
            .duration_since(UNIX_EPOCH)
            .map(|since| since.as_secs() as i64)
            .unwrap_or(0);
        let exp = self
            .exp
            .ok_or_else(|| SsoError::internal("ID token has no exp claim"))?;
        if exp + CLOCK_SKEW_SECS < now {
            return Err(SsoError::internal("ID token has expired"));
        }
        if let Some(iat) = self.iat {
            if iat - CLOCK_SKEW_SECS > now {
                return Err(SsoError::internal("ID token was issued in the future"));
            }
        }

        // Logto echoes the `nonce` into the ID token. Tolerate a provider
        // that omits it (the code is still bound to this browser by the
        // single-use `state` and the PKCE verifier), but reject a mismatch.
        match self.nonce.as_deref() {
            Some(nonce) if nonce != expected_nonce => {
                return Err(SsoError::internal("ID token nonce mismatch"));
            }
            None => eprintln!("[WARN] SSO ID token has no nonce claim; continuing"),
            Some(_) => {}
        }

        if self.sub.is_none() {
            return Err(SsoError::internal("ID token has no sub claim"));
        }
        Ok(())
    }
}

fn verify_signature(key: &Jwk, signing_input: &[u8], signature: &[u8]) -> Result<(), ()> {
    let public_key = key.public_key_bytes().map_err(|_| ())?;
    let verifier = ring::signature::UnparsedPublicKey::new(
        &ring::signature::ECDSA_P384_SHA384_FIXED,
        &public_key,
    );
    verifier.verify(signing_input, signature).map_err(|_| ())
}

struct ParsedJwt {
    header: JwtHeader,
    claims: JwtClaims,
    signing_input: String,
    signature: Vec<u8>,
}

fn split_jwt(token: &str) -> Result<ParsedJwt, SsoError> {
    let mut parts = token.split('.');
    let header_b64 = parts
        .next()
        .ok_or_else(|| SsoError::internal("malformed ID token"))?;
    let payload_b64 = parts
        .next()
        .ok_or_else(|| SsoError::internal("malformed ID token"))?;
    let signature_b64 = parts
        .next()
        .ok_or_else(|| SsoError::internal("malformed ID token"))?;
    if parts.next().is_some() {
        return Err(SsoError::internal("malformed ID token: too many segments"));
    }

    let decode = |value: &str| {
        URL_SAFE_NO_PAD.decode(value.as_bytes()).map_err(|err| {
            SsoError::internal(format!("malformed ID token: invalid base64url: {err}"))
        })
    };
    let header: JwtHeader = serde_json::from_slice(&decode(header_b64)?)
        .map_err(|err| SsoError::internal(format!("malformed ID token header: {err}")))?;
    let claims: JwtClaims = serde_json::from_slice(&decode(payload_b64)?)
        .map_err(|err| SsoError::internal(format!("malformed ID token claims: {err}")))?;
    let signature = decode(signature_b64)?;

    Ok(ParsedJwt {
        header,
        claims,
        signing_input: format!("{header_b64}.{payload_b64}"),
        signature,
    })
}

// ---------------------------------------------------------------------------
// Helpers
// ---------------------------------------------------------------------------

/// The SSO session referenced by the current request, if any.
pub fn session_from_cookies(
    cookies: &tower_cookies::Cookies,
    state: &crate::state::AppState,
) -> Option<SsoSession> {
    cookies
        .get(SESSION_COOKIE)
        .and_then(|cookie| state.sso.get_session(cookie.value()))
}

/// Gate middleware: redirect unauthenticated browser requests to the SSO
/// login and answer unauthenticated API requests with `401`.
pub async fn require_sso(
    State(state): State<std::sync::Arc<WrappedState>>,
    req: Request,
    next: Next,
) -> Response {
    // Inside a nested router axum strips the base path from `req.uri()`, so
    // read the original URI (which still contains it) for the public-path
    // check and for the post-login redirect target.
    let original_uri = req
        .extensions()
        .get::<axum::extract::OriginalUri>()
        .map(|original| original.0.clone());
    let request_path = original_uri
        .as_ref()
        .map(|uri| uri.path().to_string())
        .unwrap_or_else(|| req.uri().path().to_string());

    if !state.app.sso.enabled() || is_public_path(&request_path, &state.base_path) {
        return next.run(req).await;
    }

    // Scripts / CI can authenticate with a Logto access token (for example one
    // obtained by exchanging a personal access token). This never creates a
    // browser session and answers failures with JSON instead of a redirect.
    if state.app.sso.bearer_enabled() {
        if let Some(token) = bearer_token(&req) {
            return match state.app.sso.authenticate_bearer(token).await {
                Ok(()) => next.run(req).await,
                Err(err) => {
                    eprintln!("[WARN] bearer authentication failed: {err}");
                    bearer_error_response(&err)
                }
            };
        }
    }

    let authenticated = req
        .extensions()
        .get::<tower_cookies::Cookies>()
        .and_then(|cookies| cookies.get(SESSION_COOKIE))
        .and_then(|cookie| state.app.sso.get_session(cookie.value()))
        .is_some();
    if authenticated {
        return next.run(req).await;
    }

    if strip_base_path(&request_path, &state.base_path).starts_with("/api/") {
        return (
            StatusCode::UNAUTHORIZED,
            [(
                axum::http::header::CONTENT_TYPE,
                "application/json; charset=utf-8",
            )],
            r#"{"error":"unauthorized","message":"SSO login required"}"#,
        )
            .into_response();
    }

    let next_url = original_uri
        .as_ref()
        .and_then(|uri| uri.path_and_query())
        .map(|path_and_query| path_and_query.as_str().to_string())
        .unwrap_or_else(|| {
            req.uri()
                .path_and_query()
                .map(|path_and_query| path_and_query.as_str().to_string())
                .unwrap_or_else(|| "/".to_string())
        });
    let encoded: String = url::form_urlencoded::byte_serialize(next_url.as_bytes()).collect();
    let login = format!("{}/sso/login?next={encoded}", state.base_path);
    Redirect::to(&login).into_response()
}

/// Paths that must stay reachable without an SSO session.
///
/// Only the OIDC callback and login/logout endpoints are public; every other
/// page and API endpoint follows the SSO gate.
fn is_public_path(path: &str, base_path: &str) -> bool {
    matches!(
        strip_base_path(path, base_path),
        "/callback" | "/sso/login" | "/sso/logout"
    )
}

/// Remove the deployment's base path so route comparisons work both with and
/// without a reverse-proxy prefix.
fn strip_base_path<'a>(path: &'a str, base_path: &str) -> &'a str {
    if base_path.is_empty() {
        return path;
    }
    match path.strip_prefix(base_path) {
        Some("") => "/",
        Some(rest) if rest.starts_with('/') => rest,
        _ => path,
    }
}

fn parse_roles(roles: &Option<Value>) -> Vec<String> {
    match roles {
        Some(Value::Array(items)) => items
            .iter()
            .filter_map(|item| match item {
                Value::String(role) => Some(role.clone()),
                Value::Object(map) => map
                    .get("name")
                    .or_else(|| map.get("role"))
                    .and_then(|value| value.as_str())
                    .map(|role| role.to_string()),
                _ => None,
            })
            .collect(),
        Some(Value::String(role)) => vec![role.clone()],
        _ => Vec::new(),
    }
}

fn identity_matches(entry: &str, sub: &str, email: Option<&str>, username: Option<&str>) -> bool {
    let entry = entry.trim().trim_start_matches("mailto:");
    [Some(sub), email, username]
        .into_iter()
        .flatten()
        .any(|value| {
            value
                .trim_start_matches("mailto:")
                .eq_ignore_ascii_case(entry)
        })
}

/// Scopes required by the deployment that are absent from `granted`.
fn missing_scopes(granted: Option<&str>, required: &[String]) -> Vec<String> {
    if required.is_empty() {
        return Vec::new();
    }
    let granted: Vec<&str> = granted.unwrap_or("").split_whitespace().collect();
    required
        .iter()
        .filter(|required| {
            !granted
                .iter()
                .any(|scope| scope.eq_ignore_ascii_case(required))
        })
        .cloned()
        .collect()
}

/// Whether the token is a structured (three-segment) JWT.
fn looks_like_jwt(token: &str) -> bool {
    let mut parts = token.split('.');
    parts.next().is_some_and(|part| !part.is_empty())
        && parts.next().is_some_and(|part| !part.is_empty())
        && parts.next().is_some_and(|part| !part.is_empty())
        && parts.next().is_none()
}

/// Extract the token from an `Authorization: Bearer <token>` header value.
fn parse_bearer_header(value: &str) -> Option<&str> {
    let (scheme, token) = value.split_once(' ')?;
    if !scheme.eq_ignore_ascii_case("bearer") {
        return None;
    }
    let token = token.trim();
    if token.is_empty() || token.chars().any(char::is_whitespace) {
        return None;
    }
    Some(token)
}

fn bearer_token(req: &Request) -> Option<&str> {
    let value = req
        .headers()
        .get(axum::http::header::AUTHORIZATION)?
        .to_str()
        .ok()?;
    parse_bearer_header(value)
}

/// JSON error response for a failed bearer authentication.
fn bearer_error_response(err: &SsoError) -> Response {
    let status = if err.denied {
        StatusCode::FORBIDDEN
    } else if err.unauthorized {
        StatusCode::UNAUTHORIZED
    } else {
        StatusCode::BAD_GATEWAY
    };
    let message = if err.denied || err.unauthorized {
        err.public.clone()
    } else {
        "Authentication service unavailable.".to_string()
    };
    let body = serde_json::json!({
        "error": status.canonical_reason().unwrap_or("error"),
        "message": message,
    })
    .to_string();
    let mut response = (
        status,
        [(
            axum::http::header::CONTENT_TYPE,
            "application/json; charset=utf-8",
        )],
        body,
    )
        .into_response();
    if status == StatusCode::UNAUTHORIZED {
        response.headers_mut().insert(
            axum::http::header::WWW_AUTHENTICATE,
            axum::http::HeaderValue::from_static("Bearer error=\"invalid_token\""),
        );
    }
    response
}

/// Cache key for a bearer token: its SHA-256, so raw tokens are not retained.
fn token_cache_key(token: &str) -> String {
    let digest = ring::digest::digest(&ring::digest::SHA256, token.as_bytes());
    URL_SAFE_NO_PAD.encode(digest.as_ref())
}

fn truncate(value: &str, max_chars: usize) -> String {
    if value.chars().count() <= max_chars {
        value.to_string()
    } else {
        let mut truncated: String = value.chars().take(max_chars).collect();
        truncated.push('…');
        truncated
    }
}

/// `len` random bytes read from the operating system.
fn random_bytes(len: usize) -> Vec<u8> {
    use std::io::Read as _;
    let mut buffer = vec![0u8; len];
    let mut file = std::fs::File::open("/dev/urandom").expect("failed to open /dev/urandom");
    file.read_exact(&mut buffer)
        .expect("failed to read /dev/urandom");
    buffer
}

fn random_token(len: usize) -> String {
    URL_SAFE_NO_PAD.encode(random_bytes(len))
}

/// PKCE S256 code challenge.
fn pkce_challenge(verifier: &str) -> String {
    let digest = ring::digest::digest(&ring::digest::SHA256, verifier.as_bytes());
    URL_SAFE_NO_PAD.encode(digest.as_ref())
}

// ---------------------------------------------------------------------------
// Tests
// ---------------------------------------------------------------------------

#[cfg(test)]
mod tests {
    use super::*;

    #[test]
    fn pkce_matches_rfc7636_vector() {
        assert_eq!(
            pkce_challenge("dBjftJeZ4CVP-mB92K27uhbUJU1p1r_wW1gFWFOEjXk"),
            "E9Melhoa2OwvFrEMTJguCHaoeK1t8URWbuGJSstw-cM"
        );
    }

    #[test]
    fn pending_login_round_trips() {
        let pending = PendingLogin {
            state: "state-value".to_string(),
            nonce: "nonce-value".to_string(),
            verifier: "verifier-value".to_string(),
            return_to: "/base/cluster/nodes?x=1".to_string(),
        };
        let decoded = PendingLogin::decode(&pending.encode()).expect("decodable");
        assert_eq!(decoded.state(), "state-value");
        assert_eq!(decoded.return_to(), "/base/cluster/nodes?x=1");
        assert!(PendingLogin::decode("not-base64!").is_none());
    }

    #[test]
    fn roles_parse_strings_and_objects() {
        let value = serde_json::json!(["viewer", {"id": "1", "name": "operator"}]);
        assert_eq!(parse_roles(&Some(value)), vec!["viewer", "operator"]);
        assert!(parse_roles(&None).is_empty());
    }

    #[test]
    fn allow_list_matches_email_username_or_subject() {
        assert!(identity_matches(
            "Alice@Example.com",
            "sub",
            Some("alice@example.com"),
            None
        ));
        assert!(identity_matches("alice", "sub", None, Some("ALICE")));
        assert!(identity_matches(
            "mailto:alice@example.com",
            "sub",
            Some("alice@example.com"),
            None
        ));
        assert!(!identity_matches(
            "bob",
            "sub",
            Some("alice@example.com"),
            None
        ));
    }

    #[test]
    fn base_path_stripping() {
        assert_eq!(strip_base_path("/p/callback", "/p"), "/callback");
        assert_eq!(strip_base_path("/p", "/p"), "/");
        assert_eq!(strip_base_path("/other/callback", "/p"), "/other/callback");
        assert_eq!(strip_base_path("/callback", ""), "/callback");
        assert!(is_public_path("/p/sso/login", "/p"));
        assert!(is_public_path("/p/callback", "/p"));
        assert!(!is_public_path("/p/nodes", "/p"));
    }

    #[test]
    fn bearer_header_parsing() {
        assert_eq!(parse_bearer_header("Bearer abc.def"), Some("abc.def"));
        assert_eq!(parse_bearer_header("bearer token123"), Some("token123"));
        assert_eq!(parse_bearer_header("Basic abc"), None);
        assert_eq!(parse_bearer_header("Bearer "), None);
        assert_eq!(parse_bearer_header("Bearer two tokens"), None);
        assert_eq!(parse_bearer_header("garbage"), None);
    }

    #[test]
    fn jwt_detection() {
        assert!(looks_like_jwt("aaa.bbb.ccc"));
        assert!(!looks_like_jwt("opaque-token"));
        assert!(!looks_like_jwt("a.b"));
        assert!(!looks_like_jwt("a.b.c.d"));
        assert!(!looks_like_jwt("a..c"));
    }

    #[test]
    fn required_scopes_are_checked() {
        let required = vec!["openid".to_string(), "roles".to_string()];
        assert!(missing_scopes(Some("openid roles profile"), &required).is_empty());
        assert_eq!(
            missing_scopes(Some("openid"), &required),
            vec!["roles".to_string()]
        );
        assert_eq!(missing_scopes(None, &required).len(), 2);
        assert!(missing_scopes(None, &[]).is_empty());
    }

    #[test]
    fn claims_reject_wrong_nonce_and_audience() {
        let cfg = SsoConfig {
            enabled: true,
            issuer: "https://sso.example/oidc".to_string(),
            client_id: "client".to_string(),
            client_secret: "secret".to_string(),
            redirect_uri: "https://example/callback".to_string(),
            scopes: vec!["openid".to_string()],
            allowed_users: Vec::new(),
            required_roles: Vec::new(),
            bearer_auth: false,
            bearer_required_scopes: Vec::new(),
            bearer_audience: String::new(),
            session_ttl_secs: 3600,
            cookie_secure: true,
            post_logout_redirect_uri: String::new(),
        };
        let now = SystemTime::now()
            .duration_since(UNIX_EPOCH)
            .unwrap()
            .as_secs() as i64;
        let claims = JwtClaims {
            iss: Some(cfg.issuer.clone()),
            aud: Some(Value::String("client".to_string())),
            sub: Some("user".to_string()),
            email: None,
            preferred_username: None,
            username: None,
            name: None,
            roles: None,
            scope: None,
            client_id: None,
            nonce: Some("nonce".to_string()),
            exp: Some(now + 300),
            iat: Some(now - 10),
        };
        assert!(claims.validate(&cfg, "nonce").is_ok());
        assert!(claims.validate(&cfg, "other").is_err());

        let bad_aud = JwtClaims {
            aud: Some(Value::String("someone-else".to_string())),
            ..claims
        };
        assert!(bad_aud.validate(&cfg, "nonce").is_err());
    }
}
