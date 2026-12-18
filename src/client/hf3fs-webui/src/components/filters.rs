use std::collections::HashMap;

/// Build the current full query string for redirect purposes.
pub fn full_query_path(base: &str, params: &HashMap<String, String>) -> String {
    use super::html_escape;
    let qs: Vec<String> = params
        .iter()
        .filter(|(_, v)| !v.is_empty())
        .map(|(k, v)| format!("{}={}", html_escape(k), html_escape(v)))
        .collect();
    if qs.is_empty() {
        base.to_string()
    } else {
        format!("{}?{}", base, qs.join("&"))
    }
}
