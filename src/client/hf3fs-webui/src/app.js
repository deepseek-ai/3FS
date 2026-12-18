/* ==========================================================================
   3FS WebUI — app shell behaviour
   --------------------------------------------------------------------------
   Kept dependency-free and defensive: every entry point is optional so the
   same bundle can be served on error pages that render without navigation.

     1. Mobile navigation drawer
     2. Sticky topbar elevation
     3. Responsive table wrapping (server-rendered tables)
     4. Card-mode labels for marked tables
     5. Small ergonomics: skip link, external link affordances, autofocus
   ========================================================================== */
(function () {
  'use strict';

  function $(sel, root) { return (root || document).querySelector(sel); }
  function $$(sel, root) {
    return Array.prototype.slice.call((root || document).querySelectorAll(sel));
  }

  /* ── 1. Mobile navigation drawer ─────────────────────────────────── */
  function initDrawer() {
    var body = document.body;
    var toggle = $('#menu-btn');
    var sidebar = $('#sidebar');
    var backdrop = $('#sidebar-backdrop');
    var closeBtn = $('#sidebar-close');
    var main = $('.main');
    if (!toggle || !sidebar) return;

    function isMobile() {
      return window.matchMedia
        ? window.matchMedia('(max-width: 1023px)').matches
        : window.innerWidth <= 1023;
    }

    function isOpen() { return body.classList.contains('nav-open'); }

    function setMainInert(on) {
      if (!main) return;
      if (on) {
        main.setAttribute('inert', '');
        if ('inert' in main) main.inert = true;
        main.setAttribute('aria-hidden', 'true');
      } else {
        main.removeAttribute('inert');
        if ('inert' in main) main.inert = false;
        main.removeAttribute('aria-hidden');
      }
    }

    function visibleFocusables() {
      var list = [];
      function add(el) {
        if (!el || list.indexOf(el) !== -1) return;
        if (el.disabled) return;
        if (el.getAttribute('aria-hidden') === 'true') return;
        if (el.getAttribute('tabindex') === '-1') return;
        if (el.closest && el.closest('[inert]')) return;
        var style = window.getComputedStyle ? window.getComputedStyle(el) : null;
        if (style && (style.visibility === 'hidden' || style.display === 'none')) return;
        if (el.getClientRects && el.getClientRects().length === 0) return;
        list.push(el);
      }
      add(closeBtn);
      $$('a[href], button, input, select, textarea, [tabindex]:not([tabindex="-1"])', sidebar).forEach(add);
      add(toggle);
      return list;
    }

    function open() {
      if (isOpen()) return;
      body.classList.add('nav-open');
      toggle.setAttribute('aria-expanded', 'true');
      sidebar.removeAttribute('aria-hidden');
      sidebar.removeAttribute('inert');
      if ('inert' in sidebar) sidebar.inert = false;
      if (backdrop) backdrop.hidden = false;
      setMainInert(true);
      if (closeBtn) {
        try { closeBtn.focus({ preventScroll: true }); } catch (e) {}
      }
    }

    function close(restoreFocus) {
      if (!isOpen()) return;
      body.classList.remove('nav-open');
      toggle.setAttribute('aria-expanded', 'false');
      if (backdrop) backdrop.hidden = true;
      setMainInert(false);
      if (isMobile()) sidebar.setAttribute('aria-hidden', 'true');
      else sidebar.removeAttribute('aria-hidden');
      if (restoreFocus !== false) {
        try { toggle.focus({ preventScroll: true }); } catch (e) {}
      }
    }

    if (isMobile()) sidebar.setAttribute('aria-hidden', 'true');

    toggle.addEventListener('click', function () {
      if (isOpen()) close(); else open();
    });
    if (backdrop) backdrop.addEventListener('click', function () { close(); });
    if (closeBtn) closeBtn.addEventListener('click', function () { close(); });
    sidebar.addEventListener('click', function (e) {
      var target = e.target;
      if (target && target.closest && target.closest('a')) close(false);
    });
    document.addEventListener('keydown', function (e) {
      if (!isOpen()) return;
      if (e.key === 'Escape') { close(); return; }
      if (e.key !== 'Tab') return;
      var focusables = visibleFocusables();
      if (!focusables.length) return;
      var first = focusables[0];
      var last = focusables[focusables.length - 1];
      var idx = focusables.indexOf(document.activeElement);
      if (e.shiftKey) {
        if (idx <= 0) {
          e.preventDefault();
          try { last.focus({ preventScroll: true }); } catch (err) {}
        }
      } else if (idx === -1 || idx === focusables.length - 1) {
        e.preventDefault();
        try { first.focus({ preventScroll: true }); } catch (err) {}
      }
    });
    window.addEventListener('resize', function () {
      if (!isMobile()) {
        if (isOpen()) close(false);
        sidebar.removeAttribute('aria-hidden');
      } else if (!isOpen()) {
        sidebar.setAttribute('aria-hidden', 'true');
      }
    });
    body.setAttribute('data-drawer-init', 'true');
  }

  /* ── 2. Sticky topbar elevation ──────────────────────────────────── */
  function initStickyTopbar() {
    var wrap = $('.topbar-wrap');
    if (!wrap) return;
    var ticking = false;
    function update() {
      ticking = false;
      var stuck = window.scrollY > 4;
      wrap.classList.toggle('is-stuck', stuck);
    }
    window.addEventListener('scroll', function () {
      if (ticking) return;
      ticking = true;
      window.requestAnimationFrame(update);
    }, { passive: true });
    update();
  }

  /* ── 3. Responsive table wrapping ────────────────────────────────── */
  function wrapTables() {
    $$('table').forEach(function (table) {
      if (table.closest('.table-wrap')) return;
      if (table.closest('.ct-root')) return;   /* the table engine owns these */
      if (table.classList.contains('cfg-code')) return; /* code view scrolls itself */
      var wrap = document.createElement('div');
      wrap.className = 'table-wrap';
      table.parentNode.insertBefore(wrap, table);
      wrap.appendChild(table);
    });
  }

  /* ── 4. Card-mode labels for wide server-rendered tables ─────────── */
  function applyCardLabels(table) {
    var headerCells = $$('thead th', table);
    if (!headerCells.length) return;
    $$('tbody tr', table).forEach(function (row) {
      var cells = row.children;
      for (var i = 0; i < cells.length; i++) {
        var label = (headerCells[i] && headerCells[i].textContent || '').trim();
        if (label) cells[i].setAttribute('data-label', label);
      }
    });
  }

  function labelResponsiveTables() {
    $$('table').forEach(function (table) {
      /* The client-side table engine renders its own card rows. */
      if (table.closest('.ct-root')) return;
      /* Config/code views keep their monospace layout. */
      if (table.classList.contains('cfg-code')) return;
      if (table.querySelector('table')) return;

      var headRows = table.querySelectorAll('thead tr');
      var headerCells = $$('thead th', table);
      var hasSpan = headerCells.some(function (th) { return th.colSpan > 1; });

      if (table.classList.contains('responsive-cards')) {
        applyCardLabels(table);
        return;
      }
      /* Only promote simple, data-like tables with enough columns. */
      if (headRows.length !== 1 || hasSpan || headerCells.length < 3) return;
      var bodyRows = table.querySelectorAll('tbody tr');
      if (bodyRows.length === 0) return;

      table.classList.add('responsive-cards');
      applyCardLabels(table);
    });
  }

  /* ── 4b. Truncated text expand/collapse ─────────────────────────── */
  function initTruncatedText() {
    function toggle(el) {
      var expanded = el.classList.toggle('is-expanded');
      el.setAttribute('aria-expanded', expanded ? 'true' : 'false');
    }
    document.addEventListener('click', function (e) {
      var el = e.target.closest && e.target.closest('.truncate-text');
      if (!el) return;
      e.preventDefault();
      toggle(el);
    });
    document.addEventListener('keydown', function (e) {
      if (e.key !== 'Enter' && e.key !== ' ') return;
      var el = e.target.closest && e.target.closest('.truncate-text');
      if (!el) return;
      e.preventDefault();
      toggle(el);
    });
  }

  /* ── 5. Small ergonomics ─────────────────────────────────────────── */
  function initErgonomics() {
    /* External links open safely in a new tab. */
    $$('a[href^="http"]').forEach(function (a) {
      try {
        var url = new URL(a.href, window.location.href);
        if (url.origin !== window.location.origin) {
          a.target = '_blank';
          a.rel = 'noopener noreferrer';
        }
      } catch (e) { /* ignore malformed hrefs */ }
    });

    /* Keep dropdown menus from being clipped when the viewport rotates. */
    window.addEventListener('orientationchange', function () {
      document.dispatchEvent(new CustomEvent('click'));
    });
  }

  function init() {
    initDrawer();
    initStickyTopbar();
    wrapTables();
    labelResponsiveTables();
    initTruncatedText();
    initErgonomics();
  }

  if (document.readyState === 'loading') {
    document.addEventListener('DOMContentLoaded', init);
  } else {
    init();
  }
})();
