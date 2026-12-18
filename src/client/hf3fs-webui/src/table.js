(function() {
/* ── Dropdown engine ──────────────────────────────────────────────────── */
var openMenu = null;

function closeAll() {
  if (openMenu) {
    openMenu.classList.remove('show');
    var trigger = document.querySelector('[data-dropdown="' + openMenu.id + '"]');
    if (trigger) {
      trigger.classList.remove('active');
      trigger.setAttribute('aria-expanded', 'false');
    }
    openMenu = null;
  }
}

function positionMenu(menu, trigger) {
  var r = trigger.getBoundingClientRect();
  var menuW = menu.offsetWidth || 250;
  var left = r.left;
  if (left + menuW > window.innerWidth - 8) left = window.innerWidth - menuW - 8;
  if (left < 8) left = 8;
  menu.style.top  = (r.bottom + 4) + 'px';
  menu.style.left = left + 'px';
}

function bindDropdowns(root) {
  root.querySelectorAll('.dropdown-trigger').forEach(function(btn) {
    if (btn._ddBound) return;
    btn._ddBound = true;
    btn.addEventListener('click', function(e) {
      e.stopPropagation();
      var menu = document.getElementById(this.getAttribute('data-dropdown'));
      if (!menu) return;
      if (menu === openMenu) { closeAll(); return; }
      closeAll();
      menu.classList.add('show');
      positionMenu(menu, this);
      this.classList.add('active');
      this.setAttribute('aria-expanded', 'true');
      openMenu = menu;
      var s = menu.querySelector('.dropdown-search');
      if (s) { s.value = ''; s.focus(); filterOptions(s); }
    });
  });
  /* NOTE: do NOT stopPropagation on .dropdown-menu — the CT table engine
     relies on click events bubbling from menu items up to the root delegate. */
  /* legacy server-side sort links */
  root.querySelectorAll('.sort-option[data-url]').forEach(function(el) {
    if (el._ddBound) return;
    el._ddBound = true;
    el.addEventListener('click', function() { window.location.href = this.getAttribute('data-url'); });
  });
  root.querySelectorAll('.dropdown-search').forEach(function(input) {
    if (input._ddBound) return;
    input._ddBound = true;
    input.addEventListener('input', function() { filterOptions(this); });
  });
}

function filterOptions(input) {
  var q = input.value.toLowerCase();
  var menu = input.closest('.dropdown-menu');
  menu.querySelectorAll('.filter-option').forEach(function(opt) {
    var lbl = opt.querySelector('.opt-label');
    var text = lbl ? lbl.textContent.toLowerCase() : '';
    opt.style.display = text.includes(q) ? '' : 'none';
  });
}

/* Close open menu only when clicking outside any dropdown menu/trigger. */
document.addEventListener('click', function(e) {
  if (!e.target.closest('.dropdown-menu') && !e.target.closest('.dropdown-trigger')) {
    closeAll();
  }
});
document.addEventListener('keydown', function(e) {
  if (e.key !== 'Escape' || !openMenu) return;
  var menuId = openMenu.id;
  var trigger = document.querySelector('[data-dropdown="' + menuId + '"]');
  closeAll();
  if (trigger) {
    try { trigger.focus({ preventScroll: true }); } catch (err) {}
  }
});
window.addEventListener('scroll', function() {
  if (openMenu) {
    var trigger = document.querySelector('[data-dropdown="' + openMenu.id + '"]');
    if (trigger) positionMenu(openMenu, trigger);
  }
}, true);
window.addEventListener('resize', function() { closeAll(); });

/* ── Client-side table engine ─────────────────────────────────────────── */
/*                                                                         */
/* Each CT table is a <div class="ct-root" data-ct-config='JSON'>         */
/* containing a <table>, <thead><tr></tr></thead>, <tbody></tbody>,        */
/* and a <div class="ct-footer"></div>.                                    */
/* Multiple CT tables on the same page are each initialized independently. */
/*                                                                         */
/* The JSON in data-ct-config has the shape:                               */
/*   { columns, rows, cluster_prefix, table_id? }                         */
/*                                                                         */
/* columns: array of {key, label, type, entity?, href_field?,             */
/*                     prefix_field?, history_field?, values?}            */
/*   type: "id"      - numeric column (numeric sort, text search)         */
/*         "text"    - text column (lexicographic sort, text search)      */
/*         "enum"    - enum column (checkbox multi-select filter);        */
/*                     renders a colored badge automatically;             */
/*                     render:"media" renders an SSD/HDD icon pill        */
/*         "link"    - ID rendered as <a href>; sort/search on raw value  */
/*                     requires col.entity (e.g. "nodes", "targets") or   */
/*                     col.href_field (row field with the full href)       */
/*                     optional col.history_field: boolean row field that */
/*                     appends a "history" badge when truthy              */
/*         "disklink" - disk index rendered as a link to /targets filtered */
/*                     by the row's node_id and this disk_index           */
/*         "targets" - array of {id,state} objects; rendered as links+    */
/*                     badges; not sortable                               */
/*         "bool"    - boolean column (text search, lexicographic sort);  */
/*                     rendered as a badge: false -> green, true -> yellow */
/*                                                                         */
/* prefix_field: optional column field for "link", "hostnodelink",        */
/*   "ctlink" and "disklink"; when set and row[prefix_field] is a         */
/*   non-empty string, it is used as the href prefix instead of           */
/*   cluster_prefix                                                       */
/* media_key: optional column field for "text"/"id"/"link"/"disklink";   */
/*   when row[media_key] is SSD/HDD, its media pill is rendered before    */
/*   the cell value                                                       */
/* rows: array of objects with plain primitive values (no pre-built HTML) */
/* cluster_prefix: string like "/mycluster" used to build hrefs           */
/* table_id: optional string to disambiguate sessionStorage keys when     */
/*           multiple tables share the same page URL                      */

/* ── Shared helpers (module scope so badgeHtml can use escHtml) ── */
var TRIGGER_ICON = '<svg class="icon icon-sm" aria-hidden="true" focusable="false"><use href="#i-chevron"/></svg>';

function escHtml(s) {
  return String(s)
    .replace(/&/g, '&amp;')
    .replace(/</g, '&lt;')
    .replace(/>/g, '&gt;')
    .replace(/"/g, '&quot;');
}

function colTruncatePx(col) {
  if (!col || col.truncate == null) return null;
  var n = Number(col.truncate);
  if (!isFinite(n) || n <= 0) return null;
  return n;
}

function truncateSpan(innerHtml, rawText, px) {
  return '<span class="cell-truncate" style="max-width:' + px + 'px" title="' +
    escHtml(String(rawText)) + '">' + innerHtml + '</span>';
}

var BADGE_COLORS = {
  /* Kept in sync with status_color() in components/display.rs. */
  'SERVING':              'green',
  'HEARTBEAT_CONNECTED':  'green',
  'PRIMARY_MGMTD':        'green',
  'UPTODATE':             'green',
  'ONLINE':               'green',
  'NORMAL':               'green',
  'OK':                   'green',
  'CR':                   'green',
  'LISTING':              'green',
  'MERGING':              'green',
  'HEARTBEAT_FAILED':     'red',
  'OFFLINE':              'red',
  'LASTSRV':              'red',
  'DAMAGED':              'red',
  'INVALID':              'red',
  'FAILED':               'red',
  'IO_FAILED':            'red',
  'UNAVAILABLE':          'red',
  'SYNCING':              'yellow',
  'PARTIAL':              'yellow',
  'UNSERVICEABLE':        'crimson',
  'CRITICAL':             'orange',
  'WAITING':              'yellow',
  'HEARTBEAT_CONNECTING': 'yellow',
  'DIRTY':                'yellow',
  'STALE':                'yellow',
  'EC':                   'yellow',
  'CR+EC':                'yellow',
  'EVICTING':             'yellow'
};

function badgeHtml(value, progress) {
  if (value == null) return '<span class="muted">\u2014</span>';
  var sVal = String(value);
  var trimmed = sVal.trim();
  if (trimmed === '' || trimmed === '-' || trimmed === '\u2014') {
    return '<span class="muted">\u2014</span>';
  }
  var color = BADGE_COLORS[sVal] || 'gray';
  /* A SYNCING badge carries the recovery progress when the row provides one:
     the label gains the percentage and a green fill grows behind the text.
     A rounded 0% keeps the plain badge, like an unknown progress. */
  if (sVal === 'SYNCING' && typeof progress === 'number' && isFinite(progress)) {
    var pct = Math.round(Math.max(0, Math.min(100, progress)) * 10) / 10;
    if (pct > 0) {
      return '<span class="badge yellow badge-sync" style="--sync-progress:' + pct.toFixed(1) + '%">' +
        'SYNCING <span class="badge-sync-pct">' + pct.toFixed(1) + '%</span></span>';
    }
  }
  return '<span class="badge ' + color + '">' + escHtml(sVal) + '</span>';
}

/* Disk media pill for enum columns with `"render": "media"` and for text
   columns with `"media_key"`. Values other than SSD/HDD (including the legacy
   UNKNOWN) return '' so unsupported clusters show no badge. */
function mediaBadgeHtml(value) {
  var sVal = String(value == null ? '' : value).trim().toUpperCase();
  if (sVal !== 'SSD' && sVal !== 'HDD') return '';
  var kind = sVal.toLowerCase();
  var title = sVal === 'SSD' ? 'Solid-state drive' : 'Hard disk drive';
  return '<span class="media-badge is-' + kind + '" title="' + title + '">' +
    '<svg class="icon" aria-hidden="true" focusable="false"><use href="#i-' + kind + '"/></svg>' +
    sVal + '</span>';
}

/* Prepend the column's media pill to an already-rendered cell value. */
function withMediaLabel(col, row, innerHtml) {
  if (!col.media_key) return innerHtml;
  var media = mediaBadgeHtml(row[col.media_key]);
  if (!media) return innerHtml;
  return '<span class="media-with-label">' + media + '<span>' + innerHtml + '</span></span>';
}

/* ── Per-table initializer ── */
function initCtTable(root, cfg) {
  var cols = cfg.columns;
  var allRows = cfg.rows;
  var clusterPrefix = cfg.cluster_prefix || '';
  if (cfg.compact) root.classList.add('compact');
  /* table_id disambiguates sessionStorage when multiple tables are on the same URL */
  var stateKey = 'ct:' + location.pathname + (cfg.table_id ? '#' + cfg.table_id : '');

  /* ── State ── */
  var sortCol = cfg.defaultSort || null;
  var sortDir = cfg.defaultSortDir || 'asc';
  var filters = {};
  var page = 1;
  var perPage = cfg.defaultPerPage || 50;

  /* Wrap the table in a scroll container so wide tables never stretch the
     page. On phones the same wrapper becomes transparent (CSS card mode). */
  var tableEl = root.querySelector('table');
  if (tableEl && !tableEl.closest('.table-wrap')) {
    var tWrap = document.createElement('div');
    tWrap.className = 'table-wrap';
    tableEl.parentNode.insertBefore(tWrap, tableEl);
    tWrap.appendChild(tableEl);
  }

  /* Read initial filter state from URL query params (f_<key>=text, fe_<key>=v1,v2).
     URL params take priority over sessionStorage for filter values. */
  var urlParams = new URLSearchParams(location.search);
  var urlHasFilters = false;
  cols.forEach(function(col) {
    var textKey = 'f_' + col.key;
    var enumKey = 'fe_' + col.key;
    if (urlParams.has(textKey)) {
      filters[col.key] = urlParams.get(textKey);
      urlHasFilters = true;
    } else if (urlParams.has(enumKey)) {
      var vals = urlParams.get(enumKey).split(',').filter(Boolean);
      if (vals.length) { filters[col.key] = new Set(vals); urlHasFilters = true; }
    }
  });

  if (!urlHasFilters) {
    try {
      var saved = JSON.parse(sessionStorage.getItem(stateKey) || 'null');
      if (saved) {
        sortCol = saved.sc || cfg.defaultSort || null;
        sortDir = saved.sd || cfg.defaultSortDir || 'asc';
        perPage = saved.pp || cfg.defaultPerPage || 50;
        (saved.f || []).forEach(function(f) {
          filters[f.k] = f.t === 'e' ? new Set(f.v) : (f.v || '');
        });
        page = saved.p || 1;
      }
    } catch(e) {}
  }

  function syncUrl() {
    var params = new URLSearchParams(location.search);
    /* Clear existing filter params first */
    cols.forEach(function(col) {
      params.delete('f_' + col.key);
      params.delete('fe_' + col.key);
    });
    /* Write current filter values */
    Object.keys(filters).forEach(function(k) {
      var f = filters[k];
      if (f instanceof Set && f.size > 0) {
        params.set('fe_' + k, Array.from(f).join(','));
      } else if (typeof f === 'string' && f.length > 0) {
        params.set('f_' + k, f);
      }
    });
    var qs = params.toString();
    var newUrl = location.pathname + (qs ? '?' + qs : '') + location.hash;
    history.replaceState(null, '', newUrl);
  }

  function saveState() {
    var fArr = [];
    Object.keys(filters).forEach(function(k) {
      var f = filters[k];
      if (f instanceof Set) {
        if (f.size > 0) fArr.push({k: k, t: 'e', v: Array.from(f)});
      } else if (f) {
        fArr.push({k: k, t: 's', v: f});
      }
    });
    try {
      sessionStorage.setItem(stateKey, JSON.stringify(
        {sc: sortCol, sd: sortDir, pp: perPage, p: page, f: fArr}
      ));
    } catch(e) {}
    syncUrl();
  }

  /* ── Helpers ── */
  function getColDef(key) {
    for (var i = 0; i < cols.length; i++) if (cols[i].key === key) return cols[i];
    return null;
  }

  /* Per-row href prefix override: col.prefix_field names a row field whose
     non-empty string value replaces cluster_prefix. */
  function resolvePrefix(col, row) {
    if (col.prefix_field) {
      var p = row[col.prefix_field];
      if (typeof p === 'string' && p !== '') return p;
    }
    return clusterPrefix;
  }

  function formatBytes(n) {
    var PIB = 1024*1024*1024*1024*1024, TIB = 1024*1024*1024*1024,
        GIB = 1024*1024*1024, MIB = 1024*1024, KIB = 1024;
    if (n >= PIB) return (n/PIB).toFixed(2) + ' PiB';
    if (n >= TIB) return (n/TIB).toFixed(2) + ' TiB';
    if (n >= GIB) return (n/GIB).toFixed(2) + ' GiB';
    if (n >= MIB) return (n/MIB).toFixed(2) + ' MiB';
    if (n >= KIB) return (n/KIB).toFixed(2) + ' KiB';
    return n + ' B';
  }

  function getSortValue(row, key) {
    var col = getColDef(key);
    if (!col) return '';
    if (col.type === 'link' || col.type === 'id' || col.type === 'bar' || col.type === 'ctlink' || col.type === 'bytes') return String(row[key] == null ? '' : row[key]);
    if (col.type === 'targets') return '';
    return String(row[key] == null ? '' : row[key]);
  }

  /* Render a single cell value to HTML based on column type */
  function renderCell(col, row) {
    var v = row[col.key];
    var truncPx = colTruncatePx(col);

    if (col.type === 'html') {
      return v == null ? '' : '<div class="cell-html">' + String(v) + '</div>';
    }

    if (col.type === 'link') {
      if (v == null || v === 0) return '';
      var href;
      if (col.href_field && row[col.href_field]) {
        /* href_field supplies the full href for the row. */
        href = String(row[col.href_field]);
      } else {
        /* entity_field allows a per-row override of col.entity */
        var entity = (col.entity_field && row[col.entity_field]) ? row[col.entity_field] : col.entity;
        href = resolvePrefix(col, row) + '/' + entity + '/' + v;
      }
      var linkHtml = '<a href="' + escHtml(href) + '" class="id-link">' + escHtml(String(v)) + '</a>';
      if (truncPx != null) linkHtml = truncateSpan(linkHtml, String(v), truncPx);
      var html = linkHtml;
      if (col.history_field && row[col.history_field]) {
        html += ' <span class="badge gray" title="This chain has recorded version changes">history</span>';
      }
      return withMediaLabel(col, row, html);
    }

    if (v == null) return '\u2014';

    if (col.type === 'bool') {
      var truthy = v === true || v === 'true' || v === 1 || v === '1';
      return '<span class="badge ' + (truthy ? 'yellow' : 'green') + '">' + (truthy ? 'Yes' : 'No') + '</span>';
    }

    if (col.type === 'enum') {
      if (col.render === 'media') {
        return mediaBadgeHtml(v) || '<span class="muted">\u2014</span>';
      }
      var progress = col.progress_key ? row[col.progress_key] : null;
      return badgeHtml(String(v), progress);
    }

    if (col.type === 'hostnodelink') {
      /* Renders a hostname as a link to /nodes?f_hostname=<v> */
      if (!v) return escHtml(String(v));
      var href = resolvePrefix(col, row) + '/nodes?f_hostname=' + encodeURIComponent(String(v));
      var linkHtml = '<a href="' + escHtml(href) + '" class="id-link">' + escHtml(String(v)) + '</a>';
      if (truncPx != null) linkHtml = truncateSpan(linkHtml, String(v), truncPx);
      return linkHtml;
    }

    if (col.type === 'ctlink') {
      /* Renders a chain-table ID as a link to /chains?ct_id=<v> */
      if (v == null || v === 0) return '';
      var href = resolvePrefix(col, row) + '/chains?ct_id=' + encodeURIComponent(String(v));
      var linkHtml = '<a href="' + escHtml(href) + '" class="id-link">' + escHtml(String(v)) + '</a>';
      if (truncPx != null) linkHtml = truncateSpan(linkHtml, String(v), truncPx);
      return linkHtml;
    }

    if (col.type === 'disklink') {
      /* Renders a disk index as a link to the Targets page, filtered to the
         row's node and disk (same URL shape as the node detail disk table). */
      if (row.node_id == null) {
        var plain = escHtml(String(v));
        plain = truncPx != null ? truncateSpan(plain, String(v), truncPx) : plain;
        return withMediaLabel(col, row, plain);
      }
      var href = resolvePrefix(col, row) + '/targets?node_id=' + encodeURIComponent(String(row.node_id)) +
        '&disk_index=' + encodeURIComponent(String(v));
      var linkHtml = '<a href="' + escHtml(href) + '" class="id-link">' + escHtml(String(v)) + '</a>';
      if (truncPx != null) linkHtml = truncateSpan(linkHtml, String(v), truncPx);
      return withMediaLabel(col, row, linkHtml);
    }

    if (col.type === 'bytes') {
      var n = parseFloat(v) || 0;
      var exact = Math.round(n);
      return '<span title="' + escHtml(String(exact)) + ' bytes">' + escHtml(formatBytes(n)) + '</span>';
    }

    if (col.type === 'bar') {
      var pct = parseFloat(v) || 0;
      var level = pct >= 90 ? 'danger' : pct >= 75 ? 'warn' : 'ok';
      return '<div class="ct-bar ct-bar-' + level + '">' +
        '<div class="ct-bar-track"><div class="ct-bar-fill" style="width:' + pct.toFixed(1) + '%"></div></div>' +
        '<span class="ct-bar-label">' + pct.toFixed(1) + '%</span>' +
      '</div>';
    }

    if (col.type === 'targets') {
      if (!Array.isArray(v) || v.length === 0) return '';
      return '<span class="ct-target-list">' + v.map(function(t) {
        var href = clusterPrefix + '/targets/' + t.id;
        var link = '<a href="' + escHtml(href) + '" class="id-link">' + escHtml(String(t.id)) + '</a>';
        return '<span class="ct-target">' + link + badgeHtml(t.state, t.progress) + '</span>';
      }).join('') + '</span>';
    }

    var rawText = String(v);
    var plainHtml = escHtml(rawText);
    if (col.media_key) {
      var media = mediaBadgeHtml(row[col.media_key]);
      if (media) {
        plainHtml = '<span class="media-with-label">' + media +
          '<span>' + plainHtml + '</span></span>';
      }
    }
    if (truncPx != null) return truncateSpan(plainHtml, rawText, truncPx);
    return plainHtml;
  }

  /* ── Filter & sort pipeline ── */
  function filterRows() {
    return allRows.filter(function(row) {
      return cols.every(function(col) {
        var f = filters[col.key];
        if (!f) return true;
        if (f instanceof Set) {
          return f.size === 0 || f.has(String(row[col.key] == null ? '' : row[col.key]));
        }
        if (col.type === 'targets') return true;
        var val = getSortValue(row, col.key);
        /* A text column carrying a media pill (e.g. Manufacturer with
           media_key) is searchable by both its text and SSD/HDD. */
        if (col.media_key) {
          var media = String(row[col.media_key] == null ? '' : row[col.media_key]).trim().toUpperCase();
          if (media === 'SSD' || media === 'HDD') val += ' ' + media;
        }
        return val.toLowerCase().indexOf(f.toLowerCase()) !== -1;
      });
    });
  }

  function sortRows(rows) {
    if (!sortCol) return rows.slice();
    var col = getColDef(sortCol);
    if (!col) return rows.slice();
    var numeric = col.type === 'id' || col.type === 'link' || col.type === 'disklink' || col.type === 'bar' || col.type === 'ctlink' || col.type === 'bytes';
    /* A status column that carries progress (SYNCING) orders rows with the
       same status by their progress, so the status sort also ranks partially
       recovered targets/disks. Unknown progress sorts before known values. */
    var progressKey = col.progress_key;
    return rows.slice().sort(function(a, b) {
      var av = getSortValue(a, sortCol);
      var bv = getSortValue(b, sortCol);
      var cmp = numeric
        ? (parseFloat(av) || 0) - (parseFloat(bv) || 0)
        : (av < bv ? -1 : av > bv ? 1 : 0);
      if (cmp === 0 && progressKey) {
        var ap = a[progressKey], bp = b[progressKey];
        var an = (typeof ap === 'number' && isFinite(ap)) ? ap : -1;
        var bn = (typeof bp === 'number' && isFinite(bp)) ? bp : -1;
        cmp = an - bn;
      }
      return sortDir === 'desc' ? -cmp : cmp;
    });
  }

  /* ── Render pipeline ── */
  function render(opts) {
    opts = opts || {};
    var filtered = filterRows();
    var sorted   = sortRows(filtered);
    var total    = sorted.length;
    var maxPage  = Math.max(1, Math.ceil(total / perPage));
    if (page > maxPage) page = maxPage;
    var start    = (page - 1) * perPage;
    var pageRows = sorted.slice(start, start + perPage);

    if (!opts.skipHeader) {
      renderHeader();
      bindDropdowns(root);
    } else {
      patchHeaderDecorations();
    }
    renderBody(pageRows, filtered.length, allRows.length);
    renderFooter(
      pageRows.length === 0 ? 0 : start + 1,
      Math.min(start + pageRows.length, total),
      total,
      filtered.length,
      allRows.length
    );

    if (opts.reopenCol) reopenMenu(opts.reopenCol);
  }

  /* ── Header ── */
  function renderHeader() {
    openMenu = null;
    var thead = root.querySelector('thead tr');
    if (!thead) return;
    thead.innerHTML = '';
    cols.forEach(function(col) {
      if (col.hidden) return;
      var th = document.createElement('th');
      th.setAttribute('scope', 'col');
      if (sortCol === col.key) {
        th.setAttribute('aria-sort', sortDir === 'asc' ? 'ascending' : 'descending');
      }
      if (col.style) th.setAttribute('style', col.style);
      th.innerHTML = buildColTh(col);
      thead.appendChild(th);
    });
  }

  function patchHeaderDecorations() {
    cols.forEach(function(col) {
      /* Each table uses a menu ID that includes the table_id to stay globally unique */
      var menuId = 'ct-dd-' + (cfg.table_id ? cfg.table_id + '-' : '') + col.key;
      var th = root.querySelector('[data-dropdown="' + menuId + '"]');
      if (!th) return;
      var headerEl = th.closest('.column-header');
      if (!headerEl) return;

      var isSorted  = sortCol === col.key;
      var arrow     = isSorted ? (sortDir === 'asc' ? ' \u2191' : ' \u2193') : '';
      var f         = filters[col.key];
      var hasFilter = (f instanceof Set && f.size > 0) || (typeof f === 'string' && f.length > 0);
      var dot       = hasFilter ? '<span class="ct-filter-dot"></span>' : '';

      var labelEl = headerEl.querySelector('.header-label');
      if (labelEl) labelEl.innerHTML = escHtml(col.label) + arrow + dot;

      var menu = document.getElementById(menuId);
      if (menu) {
        menu.querySelectorAll('.sort-option[data-ct-col]').forEach(function(opt) {
          var dir = opt.getAttribute('data-ct-sort');
          var isActive = (dir === '' && !sortCol) ||
                         (dir === 'asc'  && sortCol === col.key && sortDir === 'asc') ||
                         (dir === 'desc' && sortCol === col.key && sortDir === 'desc');
          opt.classList.toggle('active-sort', isActive);
        });
        if (col.type === 'enum') {
          var active = filters[col.key];
          if (!(active instanceof Set)) active = new Set();
          menu.querySelectorAll('.ct-enum-opt').forEach(function(opt) {
            var v = opt.getAttribute('data-ct-val');
            var isActive = active.has(v);
            opt.classList.toggle('active', isActive);
            opt.setAttribute('aria-checked', isActive ? 'true' : 'false');
            var cb = opt.querySelector('.checkbox');
            if (cb) cb.innerHTML = isActive ? '&#10003;' : '';
          });
          var allSel = col.values && col.values.every(function(v) { return active.has(v); });
          var selAllBtn = menu.querySelector('.ct-sel-all');
          if (selAllBtn) selAllBtn.classList.toggle('active', !!allSel);
        }
      }
    });
  }

  function buildColTh(col) {
    /* Prefix menu IDs with table_id to keep them unique across multiple tables */
    var menuId = 'ct-dd-' + (cfg.table_id ? cfg.table_id + '-' : '') + col.key;
    var isSorted  = sortCol === col.key;
    var arrow     = isSorted ? (sortDir === 'asc' ? ' \u2191' : ' \u2193') : '';
    var f         = filters[col.key];
    var hasFilter = (f instanceof Set && f.size > 0) || (typeof f === 'string' && f.length > 0);
    var dot       = hasFilter ? '<span class="ct-filter-dot"></span>' : '';

    return '<div class="column-header">' +
        '<button type="button" class="header-label" data-ct-sort-header="' + escHtml(col.key) + '" title="Sort by ' + escHtml(col.label) + '">' + escHtml(col.label) + arrow + dot + '</button>' +
        '<button type="button" class="dropdown-trigger" aria-label="Options for ' + escHtml(col.label) + '" aria-haspopup="menu" aria-expanded="false" title="Sort / filter" data-dropdown="' + menuId + '">' + TRIGGER_ICON + '</button>' +
        '<div class="dropdown-menu" id="' + menuId + '" role="menu">' +
          buildColMenu(col, menuId) +
        '</div>' +
      '</div>';
  }

  function buildColMenu(col, menuId) {
    var noSortAct = !sortCol ? ' active-sort' : '';
    var ascAct    = (sortCol === col.key && sortDir === 'asc')  ? ' active-sort' : '';
    var descAct   = (sortCol === col.key && sortDir === 'desc') ? ' active-sort' : '';

    var h =
      '<button type="button" class="dropdown-option sort-option' + noSortAct + '" role="menuitem" data-ct-sort="" data-ct-col="' + escHtml(col.key) + '">\u2298 No Sort</button>' +
      '<button type="button" class="dropdown-option sort-option' + ascAct  + '" role="menuitem" data-ct-sort="asc"  data-ct-col="' + escHtml(col.key) + '">\u2191 Ascending</button>' +
      '<button type="button" class="dropdown-option sort-option' + descAct + '" role="menuitem" data-ct-sort="desc" data-ct-col="' + escHtml(col.key) + '">\u2193 Descending</button>' +
      '<div class="dropdown-divider"></div>';

    if (col.type === 'enum' && col.values && col.values.length > 0) {
      var active = filters[col.key];
      if (!(active instanceof Set)) active = new Set();
      var allSel = col.values.every(function(v) { return active.has(v); });

      h += '<input type="text" class="dropdown-search ct-enum-search" placeholder="Search..." autocomplete="off" aria-label="Filter ' + escHtml(col.label) + '">' +
        '<div class="dropdown-select-controls">' +
          '<button type="button" class="select-control ct-sel-all' + (allSel ? ' active' : '') + '" data-ct-col="' + escHtml(col.key) + '">&#10003; Select All</button>' +
          '<button type="button" class="select-control ct-sel-none" data-ct-col="' + escHtml(col.key) + '">&#10007; Clear</button>' +
        '</div>' +
        '<div class="dropdown-divider"></div>' +
        '<div class="dropdown-options">';
      col.values.forEach(function(v) {
        var isActive = active.has(v);
        h += '<button type="button" class="dropdown-option filter-option ct-enum-opt' + (isActive ? ' active' : '') + '"' +
               ' role="menuitemcheckbox" aria-checked="' + (isActive ? 'true' : 'false') + '"' +
               ' data-ct-col="' + escHtml(col.key) + '" data-ct-val="' + escHtml(v) + '">' +
               '<span class="checkbox">' + (isActive ? '&#10003;' : '') + '</span>' +
               '<span class="opt-label">' + escHtml(v) + '</span>' +
             '</button>';
      });
      h += '</div>';
    } else if (col.type !== 'targets') {
      var curVal = (typeof filters[col.key] === 'string') ? filters[col.key] : '';
      var searchHint = col.media_key ? col.label + ' / SSD / HDD' : col.label;
      h += '<div style="padding:8px 10px">' +
             '<input type="text" class="ct-text-search"' +
               ' placeholder="Search ' + escHtml(searchHint) + '\u2026"' +
               ' aria-label="Filter ' + escHtml(searchHint) + '"' +
               ' data-ct-col="' + escHtml(col.key) + '"' +
               ' value="' + escHtml(curVal) + '"' +
               ' style="width:100%;box-sizing:border-box;border:1px solid #e2e8f0;border-radius:4px;padding:5px 8px;font-size:13px">' +
           '</div>';
    }
    return h;
  }

  /* ── Body ── */
  function renderBody(pageRows, totalFiltered, totalAll) {
    var tbody = root.querySelector('tbody');
    if (!tbody) return;
    var visibleCols = cols.filter(function(col) { return !col.hidden; });
    if (pageRows.length === 0) {
      if (totalAll === 0) {
        var emptyMsg = cfg.emptyMessage || 'No rows available yet.';
        tbody.innerHTML = '<tr class="ct-empty-row"><td colspan="' + visibleCols.length + '">' +
          '<div class="ct-empty">' +
            '<svg class="icon" aria-hidden="true" focusable="false"><use href="#i-info"/></svg>' +
            '<strong>No data</strong>' +
            '<span>' + escHtml(emptyMsg) + '</span>' +
          '</div>' +
        '</td></tr>';
      } else {
        tbody.innerHTML = '<tr class="ct-empty-row"><td colspan="' + visibleCols.length + '">' +
          '<div class="ct-empty">' +
            '<svg class="icon" aria-hidden="true" focusable="false"><use href="#i-info"/></svg>' +
            '<strong>No matching rows</strong>' +
            '<span>Adjust or clear the column filters to see results.</span>' +
            '<button type="button" class="btn-secondary btn-sm ct-clear-filters">Clear filters</button>' +
          '</div>' +
        '</td></tr>';
      }
      return;
    }
    tbody.innerHTML = pageRows.map(function(row) {
      return '<tr>' + visibleCols.map(function(col) {
        var style = col.style ? ' style="' + col.style + '"' : '';
        var label = escHtml(col.label || '');
        return '<td' + style + ' data-label="' + label +
          '" data-col-type="' + escHtml(col.type || 'text') + '">' + renderCell(col, row) + '</td>';
      }).join('') + '</tr>';
    }).join('');
  }

  /* ── Footer ── */
  function renderFooter(from, to, filtered, totalFiltered, totalAll) {
    var footer = root.querySelector('.ct-footer');
    if (!footer) return;
    var maxPage = Math.max(1, Math.ceil(filtered / perPage));

    function fmtCount(n) { return Number(n || 0).toLocaleString(); }

    var countTxt = totalFiltered === totalAll
      ? 'Showing ' + fmtCount(from) + '\u2013' + fmtCount(to) + ' of ' + fmtCount(totalAll)
      : 'Showing ' + fmtCount(from) + '\u2013' + fmtCount(to) + ' of ' + fmtCount(totalFiltered) +
        ' (filtered from ' + fmtCount(totalAll) + ')';
    if (maxPage > 1) countTxt += ' \u00b7 page ' + fmtCount(page) + ' / ' + fmtCount(maxPage);

    /* A single page needs no pagination controls at all. */
    if (maxPage <= 1) {
      footer.innerHTML = '<div class="count-info" aria-live="polite">' + countTxt + '</div>';
      return;
    }

    var perPageOpts = [10, 20, 25, 50, 100, 250, 500];
    if (perPageOpts.indexOf(Number(perPage)) === -1 && Number(perPage) > 0) {
      perPageOpts.push(Number(perPage));
    }
    perPageOpts.sort(function(a, b) { return a - b; });

    var pg = '<div class="ct-pagination">';
    pg += '<select class="ct-per-page" aria-label="Rows per page">';
    perPageOpts.forEach(function(n) {
      var sel = Number(n) === Number(perPage) ? ' selected' : '';
      pg += '<option value="' + n + '"' + sel + '>' + n + ' / page</option>';
    });
    pg += '</select>';

    pg += '<button type="button" class="ct-pg-btn" data-ct-page="' + Math.max(1, page - 1) +
      '" aria-label="Previous page"' + (page <= 1 ? ' disabled' : '') + '>&larr;</button>';

    var W = 5;
    var lo = Math.max(1, page - Math.floor(W / 2));
    var hi = Math.min(maxPage, lo + W - 1);
    lo = Math.max(1, hi - W + 1);
    if (lo > 1) {
      pg += '<button type="button" class="ct-pg-btn" data-ct-page="1">1</button>';
      if (lo > 2) pg += '<span class="ct-pg-ellipsis" aria-hidden="true">\u2026</span>';
    }
    for (var p = lo; p <= hi; p++) {
      pg += '<button type="button" class="ct-pg-btn' + (p === page ? ' active' : '') + '"' +
        (p === page ? ' aria-current="page"' : '') + ' data-ct-page="' + p + '">' + p + '</button>';
    }
    if (hi < maxPage) {
      if (hi < maxPage - 1) pg += '<span class="ct-pg-ellipsis" aria-hidden="true">\u2026</span>';
      pg += '<button type="button" class="ct-pg-btn" data-ct-page="' + maxPage + '">' + maxPage + '</button>';
    }

    pg += '<button type="button" class="ct-pg-btn" data-ct-page="' + Math.min(maxPage, page + 1) +
      '" aria-label="Next page"' + (page >= maxPage ? ' disabled' : '') + '>&rarr;</button>';
    pg += '</div>';

    footer.innerHTML = '<div class="count-info" aria-live="polite">' + countTxt + '</div>' + pg;

    footer.querySelector('.ct-per-page').addEventListener('change', function() {
      perPage = parseInt(this.value, 10); page = 1; saveState(); render(); scrollRootIntoView();
    });
    footer.querySelectorAll('.ct-pg-btn:not([disabled])').forEach(function(btn) {
      btn.addEventListener('click', function() {
        page = parseInt(this.getAttribute('data-ct-page'), 10); saveState(); render(); scrollRootIntoView();
      });
    });
  }

  function scrollRootIntoView() {
    try {
      var rect = root.getBoundingClientRect();
      if (rect.top < 0) root.scrollIntoView({ block: 'nearest' });
    } catch (e) {}
  }

  function reopenMenu(colKey) {
    var menuId = 'ct-dd-' + (cfg.table_id ? cfg.table_id + '-' : '') + colKey;
    var menu    = document.getElementById(menuId);
    var trigger = root.querySelector('[data-dropdown="' + menuId + '"]');
    if (menu && trigger) {
      menu.classList.add('show');
      positionMenu(menu, trigger);
      trigger.classList.add('active');
      trigger.setAttribute('aria-expanded', 'true');
      openMenu = menu;
    }
  }

  /* ── Event delegation ── */
  root.addEventListener('click', function(e) {
    var clearEl = e.target.closest('.ct-clear-filters');
    if (clearEl) {
      e.preventDefault(); e.stopPropagation();
      filters = {};
      page = 1; closeAll(); saveState();
      render();
      return;
    }
    var headerSortEl = e.target.closest('[data-ct-sort-header]');
    if (headerSortEl) {
      e.preventDefault(); e.stopPropagation();
      var sortKey = headerSortEl.getAttribute('data-ct-sort-header');
      if (sortCol !== sortKey) {
        sortCol = sortKey; sortDir = 'asc';
      } else if (sortDir === 'asc') {
        sortDir = 'desc';
      } else if (sortDir === 'desc') {
        sortCol = null; sortDir = 'asc';
      } else {
        sortDir = 'asc';
      }
      page = 1; closeAll(); saveState();
      render();
      return;
    }
    var sortEl = e.target.closest('[data-ct-sort]');
    if (sortEl) {
      e.stopPropagation();
      var col = sortEl.getAttribute('data-ct-col');
      var dir = sortEl.getAttribute('data-ct-sort');
      if (dir === '') { sortCol = null; } else { sortCol = col; sortDir = dir; }
      page = 1; closeAll(); saveState();
      render();
      return;
    }
    var enumEl = e.target.closest('.ct-enum-opt');
    if (enumEl) {
      e.preventDefault(); e.stopPropagation();
      var col = enumEl.getAttribute('data-ct-col');
      var val = enumEl.getAttribute('data-ct-val');
      var s = filters[col];
      if (!(s instanceof Set)) s = new Set();
      if (s.has(val)) s.delete(val); else s.add(val);
      filters[col] = s;
      page = 1; saveState();
      render({skipHeader: true, reopenCol: col});
      return;
    }
    var selAll = e.target.closest('.ct-sel-all');
    if (selAll) {
      e.preventDefault(); e.stopPropagation();
      var col = selAll.getAttribute('data-ct-col');
      var colDef = getColDef(col);
      if (colDef && colDef.values) filters[col] = new Set(colDef.values);
      page = 1; saveState();
      render({skipHeader: true, reopenCol: col});
      return;
    }
    var selNone = e.target.closest('.ct-sel-none');
    if (selNone) {
      e.preventDefault(); e.stopPropagation();
      var col = selNone.getAttribute('data-ct-col');
      filters[col] = new Set();
      page = 1; saveState();
      render({skipHeader: true, reopenCol: col});
      return;
    }
  });

  var textTimers = {};
  root.addEventListener('input', function(e) {
    var inp = e.target.closest('.ct-text-search');
    if (inp) {
      var col = inp.getAttribute('data-ct-col');
      clearTimeout(textTimers[col]);
      var val = inp.value;
      textTimers[col] = setTimeout(function() {
        filters[col] = val;
        page = 1; saveState();
        render({skipHeader: true, reopenCol: col});
      }, 200);
    }
  });

  render();
}

/* ── Bootstrap: initialize all CT tables on the page ── */
document.addEventListener('DOMContentLoaded', function() {
  /* bind dropdowns for non-CT pages (e.g. detail pages) */
  bindDropdowns(document);

  /* Support legacy window.__CT_TABLE__ for backward compat (single-table pages) */
  if (window.__CT_TABLE__) {
    var legacyRoot = document.getElementById('ct-root');
    if (legacyRoot) {
      legacyRoot.classList.add('ct-root');
      initCtTable(legacyRoot, window.__CT_TABLE__);
    }
  }

  /* New multi-table pattern: <div class="ct-root" data-ct-config='JSON'> */
  document.querySelectorAll('.ct-root[data-ct-config]').forEach(function(root) {
    try {
      var cfg = JSON.parse(root.getAttribute('data-ct-config'));
      initCtTable(root, cfg);
    } catch(e) {
      console.error('CT table init error:', e);
    }
  });

  /* Script-based multi-table: <div class="ct-root" id="ct-foo">
     looks up window.__CT_FOO__ (id with "ct-" prefix → uppercase key). */
  document.querySelectorAll('.ct-root[id]:not([data-ct-config])').forEach(function(root) {
    var id = root.id;
    if (id === 'ct-root') return; /* skip legacy */
    var key = '__CT_' + id.replace(/^ct-/, '').toUpperCase().replace(/-/g, '_') + '__';
    var cfg = window[key];
    if (cfg) initCtTable(root, cfg);
  });

  /* ── GC bar hover popup positioning ─────────────────── */
  /* Position .gc-bar-popup (position:fixed) near the bar on hover,
     clamping to viewport edges so it never gets clipped. */
  document.addEventListener('mouseenter', function(e) {
    var wrap = e.target.closest && e.target.closest('.gc-bar-wrap');
    if (!wrap) return;
    var popup = wrap.querySelector('.gc-bar-popup');
    if (!popup) return;
    popup.style.display = 'block';
    var rect = wrap.getBoundingClientRect();
    var pw = popup.offsetWidth, ph = popup.offsetHeight;
    var vw = window.innerWidth, vh = window.innerHeight;
    /* Horizontal: align left edge with bar, clamp to viewport */
    var left = rect.left;
    if (left + pw > vw - 8) left = vw - pw - 8;
    if (left < 8) left = 8;
    /* Vertical: pick whichever side (above/below) has more room */
    var spaceBelow = vh - rect.bottom - 8;
    var spaceAbove = rect.top - 8;
    var top;
    if (ph <= spaceBelow) {
      top = rect.bottom + 6;
    } else if (ph <= spaceAbove) {
      top = rect.top - ph - 6;
    } else if (spaceBelow >= spaceAbove) {
      top = rect.bottom + 6; /* below, will scroll within max-height */
    } else {
      top = rect.top - ph - 6;
    }
    popup.style.left = left + 'px';
    popup.style.top = top + 'px';
    popup.style.maxHeight = Math.max(spaceBelow, spaceAbove) + 'px';
  }, true);
  document.addEventListener('mouseleave', function(e) {
    var wrap = e.target.closest && e.target.closest('.gc-bar-wrap');
    if (!wrap) return;
    var popup = wrap.querySelector('.gc-bar-popup');
    if (popup) popup.style.display = 'none';
  }, true);

  /* ── GC distribution hover popup positioning ─────────── */
  /* Position .gc-hs-popup (position:fixed) near its .gc-hs-wrap trigger on
     hover, clamping to viewport edges so it is never clipped. Used by the
     hotspot-root and reuse-age distribution popups. */
  document.addEventListener('mouseenter', function(e) {
    var wrap = e.target.closest && e.target.closest('.gc-hs-wrap');
    if (!wrap) return;
    var popup = wrap.querySelector('.gc-hs-popup');
    if (!popup) return;
    /* Make it measurable, then position. */
    popup.style.display = 'block';
    popup.style.maxHeight = 'none';
    var rect = wrap.getBoundingClientRect();
    var pw = popup.offsetWidth, ph = popup.offsetHeight;
    var vw = window.innerWidth, vh = window.innerHeight;
    /* Horizontal: align left edge with trigger, clamp to viewport. */
    var left = rect.left;
    if (left + pw > vw - 8) left = vw - pw - 8;
    if (left < 8) left = 8;
    /* Vertical: pick whichever side (above/below) has more room. */
    var spaceBelow = vh - rect.bottom - 8;
    var spaceAbove = rect.top - 8;
    var top;
    if (ph <= spaceBelow) {
      top = rect.bottom + 4;
    } else if (ph <= spaceAbove) {
      top = rect.top - ph - 4;
    } else if (spaceBelow >= spaceAbove) {
      top = rect.bottom + 4;
      popup.style.maxHeight = spaceBelow + 'px';
    } else {
      top = 8;
      popup.style.maxHeight = spaceAbove + 'px';
    }
    popup.style.overflow = 'auto';
    popup.style.left = left + 'px';
    popup.style.top = top + 'px';
  }, true);
  document.addEventListener('mouseleave', function(e) {
    var wrap = e.target.closest && e.target.closest('.gc-hs-wrap');
    if (!wrap) return;
    var popup = wrap.querySelector('.gc-hs-popup');
    if (popup) popup.style.display = 'none';
  }, true);
});
})();
