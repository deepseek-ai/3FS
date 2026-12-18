(function() {
'use strict';

document.addEventListener('DOMContentLoaded', function() {
  var container = document.getElementById('disk-alerts');
  var status = document.getElementById('disk-alert-status');
  var desktopButton = document.getElementById('disk-alert-desktop');
  if (!container || !status || !desktopButton) return;

  var endpoint = container.dataset.api;
  var basePath = container.dataset.basePath || '';
  var storagePrefix = 'hf3fs:disk-alerts:' + endpoint;
  var sessionKey = storagePrefix + ':session';
  var desktopKey = storagePrefix + ':desktop-enabled';
  var desktopCursorKey = storagePrefix + ':desktop-cursor';
  var timer = null;
  var inFlight = false;
  var stopped = false;
  var controller = null;
  var permissionPending = false;
  var desktopUnavailable = false;

  function readStorage(storage, key) {
    try { return window[storage].getItem(key); } catch (_) { return null; }
  }
  function writeStorage(storage, key, value) {
    try { window[storage].setItem(key, value); } catch (_) { /* Keep monitoring in memory. */ }
  }
  function readJson(storage, key) {
    try { return JSON.parse(readStorage(storage, key)); } catch (_) { return null; }
  }
  function validCursor(value) {
    return value && typeof value.instance === 'string' && value.instance.length > 0 &&
      Number.isSafeInteger(value.cursor) && value.cursor >= 0;
  }
  function validEvent(event) {
    return event && Number.isSafeInteger(event.id) && event.id > 0 &&
      typeof event.cluster === 'string' && typeof event.detected_at === 'string' &&
      ['previous_count', 'count', 'current_nodes', 'stale_nodes', 'unavailable_nodes'].every(function(key) {
        return Number.isSafeInteger(event[key]) && event[key] >= 0;
      }) && event.count > event.previous_count;
  }

  var saved = readJson('sessionStorage', sessionKey);
  var state = validCursor(saved) ? saved : {instance: '', cursor: 0, pending: []};
  state.pending = Array.isArray(state.pending) ? state.pending.filter(validEvent).slice(-256) : [];
  var desktopEnabled = readStorage('localStorage', desktopKey) === 'true';
  var desktopCursor = readJson('localStorage', desktopCursorKey);

  function saveSession() {
    writeStorage('sessionStorage', sessionKey, JSON.stringify(state));
  }
  function diskUrl(event) {
    return basePath + '/' + encodeURIComponent(event.cluster) +
      '/storages?fe_disk_error_status=IO_FAILED#ct-storage-ce';
  }
  function description(event) {
    return event.cluster + ': Abnormal Disks ' + event.previous_count + ' → ' + event.count +
      ' (+' + (event.count - event.previous_count) + ')';
  }
  function element(tag, className, text) {
    var node = document.createElement(tag);
    if (className) node.className = className;
    if (text) node.textContent = text;
    return node;
  }
  function renderPending() {
    container.replaceChildren();
    state.pending.slice().reverse().forEach(function(event) {
      var toast = element('section', 'disk-alert-toast');
      toast.setAttribute('role', 'alert');
      var close = element('button', 'disk-alert-close', '×');
      close.type = 'button';
      close.setAttribute('aria-label', 'Dismiss disk alert for ' + event.cluster);
      close.addEventListener('click', function() {
        state.pending = state.pending.filter(function(item) { return item.id !== event.id; });
        saveSession();
        toast.remove();
      });
      toast.appendChild(close);
      toast.appendChild(element('strong', 'disk-alert-title', 'Disk failures increased'));
      toast.appendChild(element('p', 'disk-alert-message', description(event)));
      toast.appendChild(element('p', 'disk-alert-time', 'Detected ' + event.detected_at));
      if (event.stale_nodes || event.unavailable_nodes) {
        toast.appendChild(element('p', 'disk-alert-coverage',
          'Includes last reports; ' + event.stale_nodes + ' stale and ' +
          event.unavailable_nodes + ' unavailable storage nodes.'));
      }
      var link = element('a', 'disk-alert-link', 'View abnormal disks →');
      link.href = diskUrl(event);
      toast.appendChild(link);
      container.appendChild(toast);
    });
  }

  function updateDesktopButton() {
    desktopButton.disabled = permissionPending;
    if (!window.isSecureContext || !('Notification' in window) || desktopUnavailable) {
      desktopButton.textContent = 'Desktop alerts unavailable';
      desktopButton.title = 'Desktop notifications require HTTPS and a supported browser. In-page alerts remain active.';
      desktopButton.disabled = true;
    } else if (Notification.permission === 'denied') {
      desktopButton.textContent = 'Desktop alerts blocked';
      desktopButton.title = 'Allow notifications in browser site settings to enable desktop alerts. In-page alerts remain active.';
      desktopButton.disabled = true;
    } else {
      desktopButton.textContent = desktopEnabled && Notification.permission === 'granted'
        ? 'Desktop alerts: On' : 'Enable desktop alerts';
      desktopButton.title = desktopEnabled && Notification.permission === 'granted'
        ? 'Click to turn off desktop alerts. In-page alerts remain active.'
        : 'Notify on Prod disk failures even when this tab is in the background.';
    }
  }
  desktopButton.addEventListener('click', async function() {
    if (desktopButton.disabled) return;
    if (desktopEnabled && Notification.permission === 'granted') {
      desktopEnabled = false;
    } else {
      permissionPending = true;
      updateDesktopButton();
      try {
        var permission = Notification.permission === 'granted'
          ? 'granted' : await Notification.requestPermission();
        desktopEnabled = permission === 'granted';
      } catch (_) {
        desktopEnabled = false;
      }
      permissionPending = false;
    }
    writeStorage('localStorage', desktopKey, String(desktopEnabled));
    updateDesktopButton();
  });
  window.addEventListener('storage', function(event) {
    if (event.key === desktopKey || event.key === null) {
      desktopEnabled = readStorage('localStorage', desktopKey) === 'true';
      updateDesktopButton();
    }
  });

  function sendDesktop(events, instance) {
    if (!desktopEnabled || desktopUnavailable || !window.isSecureContext ||
        !('Notification' in window) || Notification.permission !== 'granted') return;
    function deliver() {
      // The preference or permission can change while another tab holds the lock.
      if (!desktopEnabled || desktopUnavailable || Notification.permission !== 'granted') return;
      var shared = readJson('localStorage', desktopCursorKey);
      if (validCursor(shared)) desktopCursor = shared;
      events.forEach(function(event) {
        if (validCursor(desktopCursor) && desktopCursor.instance === instance &&
            desktopCursor.cursor >= event.id) return;
        try {
          var notification = new Notification('3FS: Disk failures increased', {
            body: description(event),
            tag: storagePrefix + ':' + instance + ':' + event.id
          });
          notification.onclick = function() {
            window.focus();
            window.location.assign(diskUrl(event));
            notification.close();
          };
          desktopCursor = {instance: instance, cursor: event.id};
          writeStorage('localStorage', desktopCursorKey, JSON.stringify(desktopCursor));
        } catch (_) {
          // Some browsers expose Notification but cannot construct desktop notifications.
          desktopUnavailable = true;
          updateDesktopButton();
        }
      });
    }
    // Serialize cross-tab desktop delivery where supported. Notification tags
    // and the shared cursor also suppress duplicates without Web Locks.
    if (navigator.locks && navigator.locks.request) {
      navigator.locks.request(storagePrefix + ':desktop-lock', deliver).catch(function() {});
    } else {
      deliver();
    }
  }

  function accept(response) {
    if (!validCursor(response) || typeof response.reset !== 'boolean' ||
        !Array.isArray(response.events) || !response.events.every(validEvent)) {
      throw new Error('Invalid disk alert response');
    }
    if (!response.reset && state.instance && response.instance !== state.instance) {
      throw new Error('Unexpected disk alert instance');
    }
    if (!response.reset && response.cursor < state.cursor) {
      throw new Error('Out-of-order disk alert response');
    }
    if (response.events.some(function(event) { return event.id > response.cursor; })) {
      throw new Error('Invalid disk alert cursor');
    }
    var pendingChanged = false;
    if (response.reset) {
      if (response.instance !== state.instance) {
        state.pending = [];
        pendingChanged = true;
      }
      // First visit or server restart: establish a baseline, without replaying history.
    } else {
      var events = response.events.filter(function(event) { return event.id > state.cursor; });
      events.sort(function(a, b) { return a.id - b.id; });
      state.pending = state.pending.concat(events).slice(-256);
      pendingChanged = events.length > 0;
      sendDesktop(events, response.instance);
    }
    state.instance = response.instance;
    state.cursor = response.cursor;
    saveSession();
    if (pendingChanged) renderPending();
  }

  async function poll() {
    if (stopped || inFlight) return;
    clearTimeout(timer);
    inFlight = true;
    controller = new AbortController();
    var timeout = setTimeout(function() { controller.abort(); }, 10000);
    try {
      var url = new URL(endpoint, window.location.href);
      if (state.instance) {
        url.searchParams.set('instance', state.instance);
        url.searchParams.set('after', state.cursor);
      }
      url.searchParams.set('_', Date.now());
      var response = await fetch(url.toString(), {
        cache: 'no-store', credentials: 'same-origin', signal: controller.signal
      });
      if (!response.ok) throw new Error('Disk alert request failed');
      var payload = await response.json();
      if (!stopped) {
        accept(payload);
        status.textContent = 'Disk alerts: Active';
        status.classList.remove('disk-alert-reconnecting');
        status.title = 'Watching abnormal disk counts in all Prod clusters.';
      }
    } catch (_) {
      if (!stopped) {
        status.textContent = 'Disk alerts: Reconnecting…';
        status.classList.add('disk-alert-reconnecting');
        status.title = 'Could not check for new disk alerts. Retrying automatically.';
      }
    } finally {
      clearTimeout(timeout);
      controller = null;
      inFlight = false;
      if (!stopped) timer = setTimeout(poll, 5000);
    }
  }
  document.addEventListener('visibilitychange', function() {
    if (document.visibilityState === 'visible') {
      updateDesktopButton();
      poll();
    }
  });
  window.addEventListener('online', poll);
  window.addEventListener('pagehide', function() {
    stopped = true;
    clearTimeout(timer);
    if (controller) controller.abort();
  });
  window.addEventListener('pageshow', function(event) {
    if (event.persisted) {
      // Another page in this tab may have consumed or dismissed alerts while
      // this document was frozen in the browser's back/forward cache.
      var latest = readJson('sessionStorage', sessionKey);
      if (validCursor(latest)) {
        state = latest;
        state.pending = Array.isArray(state.pending) ? state.pending.filter(validEvent).slice(-256) : [];
      }
      var preference = readStorage('localStorage', desktopKey);
      if (preference !== null) desktopEnabled = preference === 'true';
      renderPending();
      updateDesktopButton();
    }
    stopped = false;
    poll();
  });
  renderPending();
  updateDesktopButton();
  poll();
});
})();
