const assert = require('node:assert/strict');
const fs = require('node:fs');
const path = require('node:path');
const test = require('node:test');
const vm = require('node:vm');

const source = fs.readFileSync(path.join(__dirname, '../src/disk_alerts.js'), 'utf8');
const endpoint = '/webui/api/disk-alerts';
const storagePrefix = 'hf3fs:disk-alerts:' + endpoint;
const sessionKey = storagePrefix + ':session';
const enabledKey = storagePrefix + ':desktop-enabled';
const desktopKey = storagePrefix + ':desktop-cursor';

class EventTarget {
  constructor() { this.listeners = new Map(); }
  addEventListener(type, callback) {
    if (!this.listeners.has(type)) this.listeners.set(type, []);
    this.listeners.get(type).push(callback);
  }
  removeEventListener(type, callback) {
    this.listeners.set(type, (this.listeners.get(type) || []).filter(fn => fn !== callback));
  }
  dispatch(type, extra = {}) {
    const event = { target: this, preventDefault() {}, stopPropagation() {}, ...extra };
    for (const callback of this.listeners.get(type) || []) callback.call(this, event);
    if (typeof this['on' + type] === 'function') this['on' + type](event);
  }
}

class Element extends EventTarget {
  constructor(tagName = 'div') {
    super();
    this.tagName = tagName.toUpperCase();
    this.children = [];
    this.dataset = {};
    this.attributes = {};
    this.style = {};
    this.className = '';
    this._text = '';
    this.classList = {
      add: (...names) => { this.className = [...new Set([...this.className.split(/\s+/).filter(Boolean), ...names])].join(' '); },
      remove: (...names) => { this.className = this.className.split(/\s+/).filter(name => !names.includes(name)).join(' '); },
      contains: name => this.className.split(/\s+/).includes(name),
      toggle: (name, enabled) => {
        const add = enabled === undefined ? !this.classList.contains(name) : enabled;
        this.classList[add ? 'add' : 'remove'](name);
        return add;
      },
    };
  }
  appendChild(child) { child.parentNode = this; this.children.push(child); return child; }
  append(...children) { children.forEach(child => this.appendChild(child)); }
  removeChild(child) { this.children = this.children.filter(item => item !== child); child.parentNode = null; return child; }
  remove() { if (this.parentNode) this.parentNode.removeChild(this); }
  replaceChildren(...children) { this.children.forEach(child => { child.parentNode = null; }); this.children = []; this._text = ''; this.append(...children); }
  set textContent(value) { this.replaceChildren(); this._text = String(value); }
  get textContent() { return this._text + this.children.map(child => child.textContent).join(''); }
  get firstChild() { return this.children[0] || null; }
  get firstElementChild() { return this.firstChild; }
  get childElementCount() { return this.children.length; }
  setAttribute(name, value) { this.attributes[name] = String(value); if (name === 'class') this.className = String(value); }
  getAttribute(name) { return this.attributes[name] ?? null; }
  querySelectorAll(selector) {
    const matches = node => selector.startsWith('.') ? node.classList.contains(selector.slice(1))
      : selector.startsWith('#') ? node.id === selector.slice(1) : node.tagName.toLowerCase() === selector;
    return this.children.flatMap(child => [...(matches(child) ? [child] : []), ...child.querySelectorAll(selector)]);
  }
  querySelector(selector) { return this.querySelectorAll(selector)[0] || null; }
  click() { this.dispatch('click'); }
}

function storage(initial = {}) {
  const values = new Map(Object.entries(initial));
  return {
    getItem(key) { return values.get(key) ?? null; },
    setItem(key, value) { values.set(key, String(value)); },
    removeItem(key) { values.delete(key); },
    clear() { values.clear(); },
  };
}

function event(id, count = 2, overrides = {}) {
  return { id, cluster: 'prod/a', previous_count: 1, count, detected_at: '2026-09-21 10:00:00', current_nodes: 3, stale_nodes: 1, unavailable_nodes: 1, ...overrides };
}

function feed(cursor, events = [], overrides = {}) {
  return { instance: 'server-1', cursor, reset: false, events, ...overrides };
}

async function settle() {
  // Let fetch(), response.json(), and optional navigator.locks callbacks finish.
  await new Promise(resolve => setImmediate(resolve));
}

function browser(options = {}) {
  const document = new EventTarget();
  const windowEvents = new EventTarget();
  const root = new Element();
  root.id = 'disk-alerts';
  root.dataset = { api: endpoint, basePath: '/webui' };
  root.setAttribute('data-api', endpoint);
  root.setAttribute('data-base-path', '/webui');
  const status = new Element('span');
  status.id = 'disk-alert-status';
  const button = new Element('button');
  button.id = 'disk-alert-desktop';
  document.body = new Element('body');
  document.body.append(root, status, button);
  document.visibilityState = 'visible';
  document.hidden = false;
  document.createElement = tag => new Element(tag);
  document.getElementById = id => document.body.querySelector('#' + id);
  document.querySelector = selector => document.body.querySelector(selector);
  document.querySelectorAll = selector => document.body.querySelectorAll(selector);

  const timers = new Map();
  let timerId = 0;
  const responses = [];
  const requests = [];
  const notifications = [];
  let permissionRequests = 0;
  class Notification {
    static permission = options.permission || 'default';
    static async requestPermission() {
      permissionRequests++;
      Notification.permission = options.permissionResult || 'granted';
      return Notification.permission;
    }
    constructor(title, notificationOptions) {
      if (options.notificationThrows) throw new Error('Desktop notifications are unavailable');
      this.title = title;
      this.options = notificationOptions;
      notifications.push(this);
    }
    close() { this.closed = true; }
  }
  const sessionStorage = options.sessionStorage || storage();
  const localStorage = options.localStorage || storage();
  const sandbox = {
    document, sessionStorage, localStorage, console, URL, URLSearchParams, AbortController,
    location: { href: 'https://example.test/webui/prod/nodes', origin: 'https://example.test', assign(url) { this.href = url; } },
    navigator: options.navigator || {},
    isSecureContext: true,
    addEventListener: windowEvents.addEventListener.bind(windowEvents),
    removeEventListener: windowEvents.removeEventListener.bind(windowEvents),
    focus() {},
    setTimeout(callback, delay) { const id = ++timerId; timers.set(id, { callback, delay }); return id; },
    clearTimeout(id) { timers.delete(id); },
    fetch(url, init) {
      requests.push({ url: String(url), init });
      if (!responses.length) return Promise.reject(new Error('No queued response'));
      return responses.shift()(init);
    },
  };
  if (options.notifications !== false) sandbox.Notification = Notification;
  sandbox.window = sandbox;
  vm.runInNewContext(source, sandbox, { filename: 'disk_alerts.js' });
  return {
    root, status, button, document, sessionStorage, localStorage, requests, notifications, timers,
    location: sandbox.location,
    permissionRequests: () => permissionRequests,
    respond(data) { responses.push(async () => ({ ok: true, json: async () => data })); },
    fail() { responses.push(async () => { throw new Error('offline'); }); },
    badJson() { responses.push(async () => ({ ok: true, json: async () => { throw new SyntaxError('invalid JSON'); } })); },
    httpError() { responses.push(async () => ({ ok: false, status: 503, json: async () => feed(999) })); },
    defer() {
      let resolve;
      responses.push(init => new Promise((done, reject) => {
        resolve = done;
        init.signal.addEventListener('abort', () => reject(new Error('aborted')));
      }));
      return data => resolve({ ok: true, json: async () => data });
    },
    async start() { document.dispatch('DOMContentLoaded'); await settle(); },
    async poll() {
      const next = [...timers.entries()].find(([, timer]) => timer.delay === 5000);
      assert.ok(next, 'the next poll is scheduled after five seconds');
      timers.delete(next[0]);
      next[1].callback();
      await settle();
    },
    async online() { windowEvents.dispatch('online'); await settle(); },
    async visible() { document.dispatch('visibilitychange'); await settle(); },
    async hide() { windowEvents.dispatch('pagehide'); await settle(); },
    async show(extra = {}) { windowEvents.dispatch('pageshow', extra); await settle(); },
    toasts() { return root.querySelectorAll('.disk-alert-toast'); },
    state() { return JSON.parse(sessionStorage.getItem(sessionKey)); },
  };
}

test('initial baseline stays quiet, then a change becomes a persistent, dismissible toast', async () => {
  const page = browser();
  page.respond(feed(10, [], { reset: true }));
  await page.start();
  assert.equal(page.toasts().length, 0);
  assert.equal(page.notifications.length, 0);
  assert.equal(page.permissionRequests(), 0);
  assert.equal(page.state().cursor, 10);
  assert.equal(new URL(page.requests[0].url, 'https://example.test').pathname, endpoint);
  assert.equal(page.requests[0].init.credentials, 'same-origin');
  assert.equal(page.requests[0].init.cache, 'no-store');

  page.respond(feed(11, [event(11)]));
  await page.poll();
  const toast = page.toasts()[0];
  assert.ok(toast);
  assert.ok(toast.textContent.includes('prod/a'));
  assert.equal(page.state().cursor, 11);
  assert.equal(page.state().pending.length, 1);
  const pollUrl = new URL(page.requests[1].url, 'https://example.test');
  assert.equal(pollUrl.searchParams.get('instance'), 'server-1');
  assert.equal(pollUrl.searchParams.get('after'), '10');
  assert.equal(page.notifications.length, 0);
  toast.querySelector('.disk-alert-close').click();
  assert.equal(page.toasts().length, 0);
  assert.equal(page.state().pending.length, 0);
});

test('failed requests preserve the cursor and retry the missed event', async () => {
  const page = browser();
  page.respond(feed(7));
  await page.start();
  for (const fail of [page.fail, page.httpError, page.badJson]) {
    fail();
    await page.poll();
    assert.equal(page.state().cursor, 7);
    assert.equal(page.toasts().length, 0);
  }
  page.respond(feed(8, [event(8)]));
  await page.poll();
  assert.equal(page.toasts().length, 1);
  assert.equal(page.state().cursor, 8);
  assert.ok(page.requests.slice(1).every(request => new URL(request.url, 'https://example.test').searchParams.get('after') === '7'));
});

test('online and visibility events cannot overlap an in-flight poll', async () => {
  const page = browser();
  const resolve = page.defer();
  await page.start();
  await page.online();
  await page.visible();
  assert.equal(page.requests.length, 1);
  resolve(feed(4));
  await settle();
  assert.equal(page.state().cursor, 4);
  assert.equal([...page.timers.values()].filter(timer => timer.delay === 5000).length, 1);
});

test('navigation restores pending toasts and resumes the saved cursor', async () => {
  const sessionStorage = storage();
  const first = browser({ sessionStorage });
  first.respond(feed(1));
  await first.start();
  first.respond(feed(2, [event(2)]));
  await first.poll();

  const second = browser({ sessionStorage });
  second.respond(feed(2));
  await second.start();
  assert.equal(second.toasts().length, 1);
  assert.equal(new URL(second.requests[0].url, 'https://example.test').searchParams.get('after'), '2');
  second.toasts()[0].querySelector('.disk-alert-close').click();
  assert.equal(second.state().pending.length, 0);
});

test('a server restart resets the baseline and clears obsolete pending events', async () => {
  const page = browser();
  page.respond(feed(5));
  await page.start();
  page.respond(feed(6, [event(6)]));
  await page.poll();
  page.respond(feed(0, [], { instance: 'server-2', reset: true }));
  await page.poll();
  assert.equal(page.toasts().length, 0);
  assert.equal(page.state().instance, 'server-2');
  assert.equal(page.state().cursor, 0);
  assert.equal(page.state().pending.length, 0);
});

test('desktop notifications require explicit opt-in and persist the preference', async () => {
  const page = browser();
  page.respond(feed(1));
  await page.start();
  assert.equal(page.permissionRequests(), 0);
  page.button.click();
  await settle();
  assert.equal(page.permissionRequests(), 1);
  assert.equal(page.localStorage.getItem(enabledKey), 'true');
  page.respond(feed(2, [event(2)]));
  await page.poll();
  assert.equal(page.toasts().length, 1);
  assert.equal(page.notifications.length, 1);
  assert.equal(JSON.parse(page.localStorage.getItem(desktopKey)).cursor, 2);
  page.button.click();
  await settle();
  page.respond(feed(3, [event(3, 3)]));
  await page.poll();
  assert.equal(page.toasts().length, 2);
  assert.equal(page.notifications.length, 1);
});

test('denied or unsupported desktop notifications do not stop in-page alerts', async () => {
  for (const options of [{ permissionResult: 'denied' }, { notifications: false }]) {
    const page = browser(options);
    page.respond(feed(1));
    await page.start();
    if (options.notifications !== false) { page.button.click(); await settle(); }
    page.respond(feed(2, [event(2)]));
    await page.poll();
    assert.equal(page.toasts().length, 1);
    assert.equal(page.notifications.length, 0);
    assert.notEqual(page.localStorage.getItem(enabledKey), 'true');
  }
});

test('a shared desktop cursor suppresses duplicate notifications in another page', async () => {
  const localStorage = storage({ [enabledKey]: 'true' });
  const one = browser({ localStorage, permission: 'granted' });
  const two = browser({ localStorage, permission: 'granted' });
  for (const page of [one, two]) {
    page.respond(feed(1));
    await page.start();
  }
  for (const page of [one, two]) {
    page.respond(feed(2, [event(2)]));
    await page.poll();
    assert.equal(page.toasts().length, 1);
  }
  assert.equal(one.notifications.length + two.notifications.length, 1);
});

test('a same-instance reset keeps undismissed alerts without replaying history', async () => {
  const page = browser();
  page.respond(feed(4));
  await page.start();
  page.respond(feed(5, [event(5)]));
  await page.poll();
  page.respond(feed(20, [], { reset: true }));
  await page.poll();
  assert.equal(page.state().cursor, 20);
  assert.equal(page.toasts().length, 1);
  assert.equal(page.state().pending[0].id, 5);
});

test('invalid or out-of-order responses cannot advance the cursor', async () => {
  const page = browser();
  page.respond(feed(4));
  await page.start();
  for (const invalid of [
    feed(3),
    feed(5, [], { instance: 'unexpected-server' }),
    feed(5, [event(6)]),
    feed(5, [event(5, -1)]),
    feed(5, [event(5, 0)]),
    feed(5, [], { cursor: '5' }),
  ]) {
    page.respond(invalid);
    await page.poll();
    assert.equal(page.state().cursor, 4);
    assert.equal(page.toasts().length, 0);
    assert.ok(page.status.classList.contains('disk-alert-reconnecting'));
  }
  page.respond(feed(5, [event(5)]));
  await page.poll();
  assert.equal(page.toasts().length, 1);
  assert.ok(!page.status.classList.contains('disk-alert-reconnecting'));
});

test('request timeout aborts the request and retries without dropping the cursor', async () => {
  const page = browser();
  page.respond(feed(4));
  await page.start();
  page.defer();
  await page.poll();
  const timeout = [...page.timers.entries()].find(([, timer]) => timer.delay === 10000);
  assert.ok(timeout);
  page.timers.delete(timeout[0]);
  timeout[1].callback();
  await settle();
  assert.equal(page.requests[1].init.signal.aborted, true);
  assert.equal(page.state().cursor, 4);
  page.respond(feed(5, [event(5)]));
  await page.poll();
  assert.equal(page.toasts().length, 1);
});

test('pagehide cancels polling and pageshow resumes from the saved cursor', async () => {
  const page = browser();
  page.respond(feed(4));
  await page.start();
  page.defer();
  await page.poll();
  await page.hide();
  assert.equal(page.requests[1].init.signal.aborted, true);
  assert.equal(page.timers.size, 0);
  await page.online();
  assert.equal(page.requests.length, 2);
  page.respond(feed(5, [event(5)]));
  await page.show();
  assert.equal(page.requests.length, 3);
  assert.equal(page.state().cursor, 5);
  assert.equal(page.toasts().length, 1);
});

test('BFCache restore reloads the cursor and dismissals saved by a newer page', async () => {
  const sessionStorage = storage();
  const localStorage = storage({ [enabledKey]: 'true' });
  const page = browser({ sessionStorage, localStorage, permission: 'granted' });
  page.respond(feed(1, [], { reset: true }));
  await page.start();
  page.respond(feed(2, [event(2)]));
  await page.poll();
  assert.equal(page.toasts().length, 1);
  assert.equal(page.notifications.length, 1);
  await page.hide();

  // A newer document in the same tab consumed another event and dismissed both.
  sessionStorage.setItem(sessionKey, JSON.stringify({ instance: 'server-1', cursor: 3, pending: [] }));
  localStorage.setItem(enabledKey, 'false');
  page.respond(feed(3));
  await page.show({ persisted: true });

  assert.equal(new URL(page.requests[2].url, 'https://example.test').searchParams.get('after'), '3');
  assert.equal(page.toasts().length, 0);
  assert.equal(page.state().cursor, 3);
  assert.equal(page.state().pending.length, 0);
  assert.equal(page.notifications.length, 1);
  assert.equal(page.button.textContent, 'Enable desktop alerts');
});

test('Web Locks serialize desktop delivery across tabs', async () => {
  const localStorage = storage({ [enabledKey]: 'true' });
  let lockCalls = 0;
  let previous = Promise.resolve();
  const navigator = { locks: { request(name, callback) {
    assert.equal(name, storagePrefix + ':desktop-lock');
    lockCalls++;
    const next = previous.then(callback);
    previous = next.catch(() => {});
    return next;
  } } };
  const pages = [browser({ localStorage, permission: 'granted', navigator }), browser({ localStorage, permission: 'granted', navigator })];
  for (const page of pages) {
    page.respond(feed(1));
    await page.start();
    page.respond(feed(2, [event(2)]));
  }
  await Promise.all(pages.map(page => page.poll()));
  assert.ok(lockCalls >= 2);
  assert.equal(pages[0].notifications.length + pages[1].notifications.length, 1);
  assert.ok(pages.every(page => page.toasts().length === 1));
});

test('turning off desktop alerts cancels delivery waiting for a Web Lock', async () => {
  const localStorage = storage({ [enabledKey]: 'true' });
  let releaseLock;
  const navigator = { locks: { request(name, callback) {
    return new Promise(resolve => { releaseLock = () => resolve(callback()); });
  } } };
  const page = browser({ localStorage, permission: 'granted', navigator });
  page.respond(feed(1, [], { reset: true }));
  await page.start();
  page.respond(feed(2, [event(2)]));
  await page.poll();
  assert.equal(page.toasts().length, 1);
  assert.equal(page.notifications.length, 0);
  assert.equal(typeof releaseLock, 'function');
  page.button.click();
  await settle();
  assert.equal(localStorage.getItem(enabledKey), 'false');
  releaseLock();
  await settle();
  assert.equal(page.notifications.length, 0);
  assert.equal(page.toasts().length, 1);
  assert.equal(localStorage.getItem(desktopKey), null);
});

test('cluster names render as text and links respect the deployment base path', async () => {
  const cluster = '<img src=x onerror=alert(1)>/a?b&c';
  const localStorage = storage({ [enabledKey]: 'true' });
  const page = browser({ localStorage, permission: 'granted' });
  page.respond(feed(1));
  await page.start();
  page.respond(feed(2, [event(2, 2, { cluster })]));
  await page.poll();
  const toast = page.toasts()[0];
  assert.ok(toast.textContent.includes(cluster));
  assert.equal(toast.querySelectorAll('img').length, 0);
  const expected = '/webui/' + encodeURIComponent(cluster) + '/storages?fe_disk_error_status=IO_FAILED#ct-storage-ce';
  assert.equal(toast.querySelector('.disk-alert-link').href, expected);
  page.notifications[0].onclick();
  assert.equal(page.location.href, expected);
  assert.equal(page.notifications[0].closed, true);
});

test('storage failures and Notification constructor failures preserve in-page monitoring', async () => {
  const unavailable = { getItem() { throw new Error('blocked'); }, setItem() { throw new Error('blocked'); } };
  const pages = [
    browser({ sessionStorage: unavailable, localStorage: unavailable }),
    browser({ localStorage: storage({ [enabledKey]: 'true' }), permission: 'granted', notificationThrows: true }),
  ];
  for (const page of pages) {
    page.respond(feed(1));
    await page.start();
    page.respond(feed(2, [event(2)]));
    await page.poll();
    assert.equal(page.toasts().length, 1);
    page.respond(feed(3, [event(3, 3)]));
    await page.poll();
    assert.equal(page.toasts().length, 2);
    assert.equal(new URL(page.requests[2].url, 'https://example.test').searchParams.get('after'), '2');
  }
});
