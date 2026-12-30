// browser.mjs — the notes page in a real, headless Chrome, driven through
// the DevTools protocol with nothing but Node (a global WebSocket, Node 22
// or later) and a Chrome binary. It checks the browser runtime's side of
// Nmerkar-Uruk.md ("Declarative event bindings", "State after an action",
// and the acceptance rows about submitting the editor): what a submit
// sends, what a patch leaves alone, and what the page shows.
//
// The gate also serves the forms fixture (tests/apps/forms) itself and
// checks the runtime's own correctness slice there: built-in validation
// before a POST, suppression of repeat submissions while a save is pending
// (a changed draft included, and preserved), $x.ready state semantics with
// no stale binding state after hydration, and patches reconciled by
// expression key — insertions and removals included, with listeners bound
// once, never duplicated.
//
//   node extensions/uruk/tests/browser.mjs <base-url>        (CHROME=<binary>)
//
// Without a Chrome binary, or without a global WebSocket, it prints why it
// skipped and exits 0: a skipped gate is unverified, not passed.
import { spawn, spawnSync } from 'node:child_process';
import { existsSync, mkdtempSync, rmSync } from 'node:fs';
import { tmpdir } from 'node:os';
import { join } from 'node:path';
import { fileURLToPath } from 'node:url';

const BASE = (process.argv[2] || '').replace(/\/$/, '');
if (!BASE) {
  console.log('browser: SKIPPED — no base URL given');
  process.exit(0);
}
const skip = (why) => { console.log(`browser: SKIPPED — ${why}`); process.exit(0); };
if (typeof WebSocket !== 'function') skip(`this Node (${process.version}) has no global WebSocket`);
const candidates = process.env.CHROME ? [process.env.CHROME] : ['google-chrome-stable', 'google-chrome', 'chromium', 'chromium-browser'];
const CHROME = candidates.find((c) => spawnSync(c, ['--version'], { stdio: 'ignore' }).status === 0);
if (!CHROME) skip('no Chrome binary (set CHROME=<binary>)');

// ---- the page's own helpers, installed after each load ----
const HELPERS = String.raw`
window.__t = { posts: [], delay: 0 };
(() => {
  const original = window.fetch;
  window.fetch = function (url, options) {
    const p = original.apply(this, arguments);
    if (options && options.method === 'POST') {
      window.__t.posts.push({ url: String(url), body: options.body, csrf: (options.headers || {})['X-Uruk-CSRF'] });
      window.__t.responses = window.__t.responses || [];
      p.then((r) => r.clone().text().then((t) => window.__t.responses.push({ status: r.status, ok: r.ok, head: t.slice(0, 60) })), (e) => window.__t.responses.push({ error: String(e) }));
      return p.then((r) => new Promise((resolve) => setTimeout(() => resolve(r), window.__t.delay)));
    }
    return p;
  };
})();
__t.form = () => document.querySelector('form[data-uruk-ev]');
__t.draft = () => document.querySelector('textarea[name=draft]');
__t.button = (text) => Array.from(__t.form().querySelectorAll('button')).find((b) => b.textContent === text);
__t.quiet = (ms) => new Promise((resolve) => setTimeout(resolve, ms));
__t.submit = () => __t.form().requestSubmit();
__t.idle = (atLeast) => new Promise((resolve) => {
  const t0 = Date.now();
  const tick = () => {
    const s = window.uruk && window.uruk.$('updateText');
    if (window.uruk && __t.posts.length >= atLeast && s && !s.pending) return resolve();
    if (Date.now() - t0 > 8000) return resolve();
    setTimeout(tick, 15);
  };
  tick();
});`;

// ---- the forms fixture's own helpers ----
const FHELPERS = String.raw`
window.__f = { posts: [], delay: 0 };
(() => {
  const original = window.fetch;
  window.fetch = function (url, options) {
    const p = original.apply(this, arguments);
    if (options && options.method === 'POST') {
      window.__f.posts.push({ url: String(url), body: options.body, csrf: (options.headers || {})['X-Uruk-CSRF'] });
      return p.then((r) => new Promise((resolve) => setTimeout(() => resolve(r), window.__f.delay)));
    }
    return p;
  };
})();
__f.form = () => document.querySelector('form[data-uruk-ev]');
__f.draft = () => document.querySelector('textarea[name=draft]');
__f.mirror = () => document.querySelector('textarea[name=mirror]');
__f.save = () => Array.from(__f.form().querySelectorAll('button')).find((b) => b.textContent === 'Save');
__f.quiet = (ms) => new Promise((resolve) => setTimeout(resolve, ms));
__f.submit = () => __f.form().requestSubmit();
__f.idle = (atLeast) => new Promise((resolve) => {
  const t0 = Date.now();
  const tick = () => {
    const s = window.uruk && window.uruk.$('saveText');
    if (window.uruk && __f.posts.length >= atLeast && s && !s.pending) return resolve();
    if (Date.now() - t0 > 8000) return resolve();
    setTimeout(tick, 15);
  };
  tick();
});
/* the data block of a patch: this page's own, with its bindings replaced */
__f.data = (bindings) => {
  const d = JSON.parse(document.getElementById('uruk-data').textContent);
  d.bindings = bindings;
  return JSON.stringify(d);
};
/* the page as the server holds it, mutated, applied in place */
__f.apply = async (mutate) => {
  const text = await (await fetch('/', { credentials: 'same-origin' })).text();
  const doc = new DOMParser().parseFromString(text, 'text/html');
  if (mutate) mutate(doc);
  window.uruk.apply(doc);
  return true;
};`;

// ---- the DevTools protocol ----
const sleep = (ms) => new Promise((resolve) => setTimeout(resolve, ms));
async function connect(port) {
  let tabs;
  for (let i = 0; i < 100; i++) {
    try { tabs = await (await fetch(`http://127.0.0.1:${port}/json`)).json(); break; } catch { await sleep(100); }
  }
  const tab = tabs && tabs.find((t) => t.type === 'page');
  if (!tab) throw new Error('Chrome exposes no page target');
  const ws = new WebSocket(tab.webSocketDebuggerUrl);
  await new Promise((resolve, reject) => { ws.onopen = resolve; ws.onerror = () => reject(new Error('DevTools socket')); });
  let next = 0;
  const waiting = new Map();
  const problems = [];
  ws.onmessage = (m) => {
    const msg = JSON.parse(m.data);
    if (msg.id && waiting.has(msg.id)) {
      const w = waiting.get(msg.id);
      waiting.delete(msg.id);
      if (msg.error) w.reject(new Error(msg.error.message)); else w.resolve(msg.result);
    } else if (msg.method === 'Runtime.exceptionThrown') {
      problems.push('exception: ' + (msg.params.exceptionDetails.exception?.description || msg.params.exceptionDetails.text));
    } else if (msg.method === 'Runtime.consoleAPICalled' && msg.params.type === 'error') {
      // a refused request logs as a resource error; the refusal itself is checked below
      const text = msg.params.args.map((a) => a.value ?? a.description ?? '').join(' ');
      if (!/Failed to load resource/.test(text)) problems.push('console.error: ' + text);
    }
  };
  const send = (method, params = {}) => new Promise((resolve, reject) => { const id = ++next; waiting.set(id, { resolve, reject }); ws.send(JSON.stringify({ id, method, params })); });
  await send('Runtime.enable');
  await send('Page.enable');
  return { send, problems, close: () => ws.close() };
}
async function evaluate(cdp, expression) {
  const r = await cdp.send('Runtime.evaluate', { expression, awaitPromise: true, returnByValue: true });
  if (r.exceptionDetails) throw new Error('in the page: ' + (r.exceptionDetails.exception?.description || r.exceptionDetails.text));
  return r.result.value;
}
async function open(cdp, path, base) {
  const target = (base || BASE) + path;
  const expectedOrigin = new URL(target).origin;
  await cdp.send('Page.navigate', { url: target });
  for (let i = 0; i < 200; i++) {
    const ready = await evaluate(cdp, 'document.readyState').catch(() => '');
    const at = await evaluate(cdp, 'location.pathname').catch(() => '');
    const origin = await evaluate(cdp, 'location.origin').catch(() => '');
    /* A previous fixture can have the same pathname on a different port;
       wait for the new origin as well as the path so we never query the old
       document before the navigation has committed. */
    if (ready === 'complete' && at === path && origin === expectedOrigin) break;
    await sleep(50);
  }
  await sleep(100);
}

// ---- a second session, without a browser ----
async function signIn(user) {
  // asked for as JSON, the sign-in answers 200 with the cookie on that response
  const r = await fetch(BASE + '/_uruk/login', { method: 'POST', body: JSON.stringify({ user }), headers: { Accept: 'application/json', 'Content-Type': 'application/json' } });
  const m = /uruk_sid=([^;]+)/.exec(r.headers.get('set-cookie') || '');
  if (!m) throw new Error('sign-in failed for ' + user);
  return m[1];
}
const noteApi = async (sid) => (await fetch(BASE + '/api/notes/1', { headers: { Cookie: 'uruk_sid=' + sid } })).json();
const csrfOf = async (sid) => /"csrf":"([^"]+)"/.exec(await (await fetch(BASE + '/notes/1', { headers: { Cookie: 'uruk_sid=' + sid } })).text())[1];
const save = async (sid, csrf, draft) => (await fetch(BASE + '/_uruk/action/updateText?__path=/notes/1', { method: 'POST', headers: { Cookie: 'uruk_sid=' + sid, 'X-Uruk-CSRF': csrf, 'Content-Type': 'application/json' }, body: JSON.stringify({ draft }) })).status;

// ---- a fixture app this gate serves itself (extensions/uruk/tests/apps/<name>) ----
const REPO = fileURLToPath(new URL('../../..', import.meta.url));
const NKBIN = process.env.NK || join(REPO, 'comp/target/release/nk');
async function startApp(name) {
  const port = 9800 + Math.floor(Math.random() * 400);
  const base = `http://127.0.0.1:${port}`;
  const tmp = mkdtempSync(join(tmpdir(), `uruk-${name}-`));
  const bin = join(tmp, name);
  const built = spawnSync(NKBIN, ['--device', 'cpu', '-c', join(REPO, 'extensions/uruk/tests/apps', name, 'main.n'), '-o', bin], { cwd: REPO, encoding: 'utf8' });
  if (built.status !== 0 || !existsSync(bin)) throw new Error(`cannot build the ${name} fixture: ${built.stdout || ''}${built.stderr || ''}`.slice(0, 300));
  const log = [];
  const srv = spawn(bin, [], { env: { ...process.env, URUK_PORT: String(port), URUK_DB: join(tmp, 'ledger.db'), URUK_POOLS: 'default:1' }, cwd: REPO, stdio: ['ignore', 'pipe', 'pipe'] });
  srv.stdout.on('data', (d) => log.push(String(d)));
  srv.stderr.on('data', (d) => log.push(String(d)));
  let up = false;
  for (let i = 0; i < 300; i++) {
    try { await (await fetch(`${base}/_uruk/me`)).text(); up = true; break; } catch { await sleep(100); }
  }
  if (!up) { srv.kill('SIGKILL'); rmSync(tmp, { recursive: true, force: true }); throw new Error(`the ${name} fixture never answered on ${base}`); }
  const stop = async () => {
    srv.kill('SIGTERM');
    await new Promise((resolve) => { const t = setTimeout(() => { srv.kill('SIGKILL'); resolve(); }, 2000); srv.once('exit', () => { clearTimeout(t); resolve(); }); });
    rmSync(tmp, { recursive: true, force: true });
  };
  return { base, log: () => log.join(''), stop };
}

// ---- the run ----
let fail = 0;
const ok = (name) => console.log('  ok    ' + name);
const bad = (name, why) => { console.log('  FAIL  ' + name + '\n      ' + why); fail++; };
// values compared as JSON with sorted keys: key order is not part of a contract
const stable = (v) => (v && typeof v === 'object' && !Array.isArray(v)) ? Object.keys(v).sort().reduce((o, k) => (o[k] = stable(v[k]), o), {}) : Array.isArray(v) ? v.map(stable) : v;
const same = (a, b) => JSON.stringify(stable(a)) === JSON.stringify(stable(b));
const check = (name, want, got) => { if (same(want, got)) ok(name); else bad(name, `got ${JSON.stringify(got)}, want ${JSON.stringify(want)}`); };

const profile = mkdtempSync(join(tmpdir(), 'uruk-browser-'));
const port = 9400 + Math.floor(Math.random() * 400);
const chrome = spawn(CHROME, ['--headless=new', `--remote-debugging-port=${port}`, `--user-data-dir=${profile}`, '--no-first-run', '--no-default-browser-check', '--disable-gpu', 'about:blank'], { stdio: 'ignore', detached: process.platform !== 'win32' });
let cdp;
try {
  cdp = await connect(port);
  const page = (expression) => evaluate(cdp, expression);

  // 1. the sign-in page, then the editor, loaded by a real browser
  await open(cdp, '/notes/1');
  check('an anonymous visit gets the sign-in form', true, await page('!!document.forms[0] && document.forms[0].action.indexOf("/_uruk/login") >= 0'));
  await page('(() => { document.querySelector("input[name=user]").value = "alice"; document.forms[0].submit(); return 1; })()');
  for (let i = 0; i < 100 && (await page('location.pathname').catch(() => '')) !== '/notes/1'; i++) await sleep(50);
  for (let i = 0; i < 100 && !(await page('!!(window.uruk && document.querySelector(\'textarea[name=draft]\'))').catch(() => false)); i++) await sleep(50);
  check('signing in lands on the editor', true, await page('!!(window.uruk && document.querySelector(\'textarea[name=draft]\'))'));
  await page(HELPERS);
  const before = (await noteApi(await signIn('alice'))).content;
  check('the textarea starts from the committed text', before, await page('__t.draft().value'));
  check('the runtime binds the form and makes the Clear button a plain button', 'button', await page('__t.button("Clear").type'));
  check('the Save button submits', 'submit', await page('__t.button("Save").type'));
  await page('__t.quiet(200)');
  check('rendering the page sends no action', 0, await page('__t.posts.length'));

  // 2. an unchanged form sends nothing
  await page('(__t.submit(), __t.quiet(300))');
  check('an unchanged form is not submitted', 0, await page('__t.posts.length'));

  // 3. a save by button: one authenticated POST; the route supplies the id; the page stays
  await page('window.__marker = 1; __t.draft().value = "Clay"; __t.button("Save").click(); __t.idle(1)');
  check('the save is one POST to the action of this page', 1, await page('__t.posts.length'));
  check('…addressed with the page it was invoked from', '/_uruk/action/updateText?__path=%2Fnotes%2F1', await page('__t.posts[0].url'));
  check('…carrying the browser argument and nothing else (no id, the token in the header)', [{ draft: 'Clay', __order: ['draft'], __contract: 1 }], await page('[JSON.parse(__t.posts[0].body)]'));
  check('…with the session\'s CSRF token', true, await page('__t.posts[0].csrf.length === 48 && __t.posts[0].csrf === uruk.data.csrf'));
  check('the page stays in place', 1, await page('window.__marker'));
  check('the binding shows the saved text', 'Clay', await page('uruk.b("text")'));
  check('…and the store holds it', { content: 'Clay', bytes: 4 }, await noteApi(await signIn('alice')));

  // 4. clearing and saving sends the empty string (a keyboard submission)
  await page('__t.draft().value = ""; __t.submit(); __t.idle(2)');
  check('a cleared note is saved as the empty string', '', await page('JSON.parse(__t.posts[1].body).draft'));
  check('…and the store is empty, not unchanged', { content: '', bytes: 0 }, await noteApi(await signIn('alice')));

  // 5. a click action inside the form runs only its action
  await page('__t.draft().value = "Keep me"; __t.button("Clear").click(); __t.idle(3)');
  check('the click action sends its explicit argument, not the form', [{ __args: [''], __contract: 1 }], await page('[JSON.parse(__t.posts[2].body)]'));
  check('…and only one request', 3, await page('__t.posts.length'));
  check('the form was not submitted: the draft is still the author\'s', 'Keep me', await page('__t.draft().value'));
  check('…and the store holds what the click action wrote', '', (await noteApi(await signIn('alice'))).content);

  // 6. two submits while a save is pending, and typing meanwhile
  await page('__t.delay = 500; __t.draft().value = "Sent"; __t.submit(); __t.submit(); __t.draft().value = "Typed meanwhile"; __t.idle(4)');
  check('a pending save is not sent twice', 4, await page('__t.posts.length'));
  check('what was sent is what was committed', 'Sent', await page('uruk.b("text")'));
  check('…and the store', 'Sent', (await noteApi(await signIn('alice'))).content);
  check('the newer draft survives the response', 'Typed meanwhile', await page('__t.draft().value'));
  await page('__t.quiet(80)'); // the promise chain finishes a tick after the state settles
  check('the save is enabled again', false, await page('__t.button("Save").disabled'));
  await page('__t.delay = 0');

  // 7. a rejected save keeps the draft and shows the failure; a retry clears it
  const other = await signIn('alice');
  await save(other, await csrfOf(other), 'Other');
  await page('__t.draft().value = "Mine"; __t.submit(); __t.idle(5)');
  check('a stale save is refused', true, await page('/revision conflict/.test(__t.form().getAttribute("data-uruk-error") || "")'));
  check('…and marked as needing the page as the server holds it', '', await page('__t.form().getAttribute("data-uruk-reload")'));
  check('the draft is kept for correction', 'Mine', await page('__t.draft().value'));
  check('nothing was committed', 'Other', (await noteApi(await signIn('alice'))).content);
  await page('(async () => { await uruk.refresh(); __t.draft().value = "Corrected"; __t.submit(); await __t.idle(6); return 1; })()');
  check('a corrected resubmission commits', 'Corrected', (await noteApi(await signIn('alice'))).content);
  check('…and clears the failure state', null, await page('__t.form().getAttribute("data-uruk-error")'));
  check('…the flag too', null, await page('__t.form().getAttribute("data-uruk-reload")'));

  // 8. markup and a closing script tag in the note display literally
  const hostile = '<b>x</b></script><script>window.__pwned = 1</script>';
  await save(other, await csrfOf(other), hostile);
  await open(cdp, '/notes/1');
  await page(HELPERS);
  check('the note displays as it was supplied', hostile, await page('__t.draft().value'));
  check('the script tag in it did not run', false, await page('!!window.__pwned'));
  check('…and is not an executable script of the page (the data block may quote it)', 0, await page('Array.from(document.scripts).filter((s) => (s.type === "" || /javascript/.test(s.type)) && s.textContent.includes("__pwned")).length'));

  // 9. the forms fixture: this gate's own app for the runtime's correctness slice
  if (!existsSync(NKBIN)) {
    console.log('  skipped the forms fixture — no compiler at ' + NKBIN);
  } else {
    let forms = null;
    try {
      forms = await startApp('forms');
      await open(cdp, '/', forms.base);
      await page('(() => { document.querySelector("input[name=user]").value = "alice"; document.forms[0].submit(); return 1; })()');
      for (let i = 0; i < 100 && (await page('location.pathname').catch(() => '')) !== '/'; i++) await sleep(50);
      for (let i = 0; i < 100 && !(await page('!!(window.uruk && document.querySelector(\'textarea[name=draft]\'))').catch(() => false)); i++) await sleep(50);
      check('the forms fixture loads and signs in', true, await page('!!(window.uruk && document.querySelector(\'textarea[name=draft]\'))'));
      await page(FHELPERS);

      // 9a. built-in validation is respected before the POST (novalidate puts the check on the runtime)
      await page('__f.quiet(150)');
      check('the fixture form opts out of the browser\'s own gating', true, await page('__f.form().noValidate'));
      await page('__f.draft().value = ""; __f.submit(); __f.quiet(200)');
      check('an invalid form is not posted', 0, await page('__f.posts.length'));
      check('…and the runtime reports the submit as skipped, invalid', { ok: true, skipped: true, invalid: true }, await page('uruk.run(__f.form(), { name: "saveText", args: [] })'));
      await page('__f.draft().value = "Hi"; __f.submit(); __f.idle(1)');
      check('a valid form posts once', 1, await page('__f.posts.length'));
      check('…carrying its field by name', 'Hi', await page('JSON.parse(__f.posts[0].body).draft'));
      await page('__f.draft().value = "Hi"; __f.submit(); __f.quiet(200)');
      check('an unchanged form still sends nothing', 1, await page('__f.posts.length'));

      // 9b. a pending save suppresses repeat submissions — a changed draft included — and the newer draft survives
      await page('__f.delay = 500; __f.draft().value = "A"; __f.submit(); __f.draft().value = "B"; __f.submit(); __f.idle(2)');
      check('a submit while a save is pending is not sent — even a changed draft', 2, await page('__f.posts.length'));
      check('what was sent is what was committed', 'A', await page('uruk.b("text")'));
      check('the newer draft survives the response', 'B', await page('__f.draft().value'));
      await page('__f.quiet(80)');
      check('the save is enabled again', false, await page('__f.save().disabled'));
      await page('__f.delay = 0; __f.submit(); __f.idle(3)');
      check('the newer draft is then sent', 3, await page('__f.posts.length'));
      check('…and committed', 'B', await page('uruk.b("text")'));
      check('an untouched text element follows the committed value', 'B', await page('__f.mirror().value'));
      check('an interpolated attribute follows it too', 'B', await page('document.querySelector("input[data-uruk-ab]").value'));

      // 9c. $ready state semantics, with no stale binding state after hydration
      await page('__f.apply((d) => { d.getElementById("uruk-data").textContent = __f.data({ text: { pending: 1 } }); Array.from(d.querySelectorAll("[data-uruk-b]")).forEach((s) => { s.setAttribute("data-uruk-p", "1"); s.textContent = ""; }); })');
      check('a pending binding is not ready', false, await page('uruk.$("text").ready'));
      check('…and its value reads as null', null, await page('uruk.b("text")'));
      check('…and the page shows it as pending', true, await page('!!document.querySelector("[data-uruk-p]")'));
      check('…its span emptied', '', await page('document.querySelector("[data-uruk-b]").textContent'));
      await page('__f.apply((d) => { d.getElementById("uruk-data").textContent = __f.data({ text: { error: "the check failed" } }); })');
      check('an error is not ready', false, await page('uruk.$("text").ready'));
      check('…and its value is null, not the old one', null, await page('uruk.b("text")'));
      check('…and the error is public', 'the check failed', await page('uruk.$("text").error'));
      await page('__f.apply((d) => { d.getElementById("uruk-data").textContent = __f.data({ text: { v: "Back" } }); })');
      check('a recovered binding is ready again', true, await page('uruk.$("text").ready'));
      check('…and its error is gone', null, await page('uruk.$("text").error'));
      await page('__f.apply((d) => { d.getElementById("uruk-data").textContent = __f.data({ text: { v: null } }); })');
      check('a present null is ready', true, await page('uruk.$("text").ready'));
      check('…and reads as null, not as something stale', null, await page('uruk.b("text")'));
      await page('__f.apply((d) => { d.getElementById("uruk-data").textContent = __f.data({}); })');
      check('a binding the fresh page no longer shows is not ready', false, await page('uruk.$("text").ready'));
      check('…and holds no stale value', null, await page('uruk.b("text")'));
      check('a patch notifies listeners', 1, await page('(async () => { window.__heard = 0; uruk.onChange(() => window.__heard++); await __f.apply(null); return window.__heard; })()'));

      // 9d. patches reconcile by expression key: insertions, removals, listeners once
      await page('__f.apply((d) => { d.querySelector("h1").textContent = "Patched"; })');
      check('static text follows the fresh page', 'Patched', await page('document.querySelector("h1").textContent'));
      await page('__f.apply((d) => { d.querySelectorAll("[data-uruk-b]")[1].remove(); })');
      check('a marked span the fresh page dropped is removed', 1, await page('document.querySelectorAll("[data-uruk-b]").length'));
      await page('__f.apply((d) => { const p = d.querySelectorAll("p")[1]; const s = d.createElement("span"); s.setAttribute("data-uruk-b", "7"); s.textContent = "Extra"; p.appendChild(s); })');
      check('a new marked span is inserted', true, await page('!!document.querySelector(\'[data-uruk-b="7"]\')'));
      check('…with its content', 'Extra', await page('document.querySelector(\'[data-uruk-b="7"]\').textContent'));
      // no listener is duplicated by a patch, and a new one is bound exactly once
      await page('window.__ae = 0; const __orig = EventTarget.prototype.addEventListener; EventTarget.prototype.addEventListener = function (type) { if (this instanceof Element && this.hasAttribute && this.hasAttribute("data-uruk-ev")) window.__ae++; return __orig.apply(this, arguments); }; 1');
      await page('__f.apply(null)');
      check('a patch adds no listener to an already-bound element', 0, await page('window.__ae'));
      await page('__f.apply((d) => { const b = d.createElement("button"); b.setAttribute("data-uruk-ev", JSON.stringify([["click", "ping()"]])); b.textContent = "Ping"; d.body.insertBefore(b, d.getElementById("uruk-data")); })');
      check('a new event-bound element gets exactly one listener', 1, await page('window.__ae'));
      check('a new event-bound element is inserted', true, await page('!!Array.from(document.querySelectorAll("button")).find((b) => b.textContent === "Ping")'));
      const posts = await page('__f.posts.length');
      await page('Array.from(document.querySelectorAll("button")).find((b) => b.textContent === "Ping").click(); __f.quiet(300)');
      check('…and its listener works: one POST follows', posts + 1, await page('__f.posts.length'));
      // a removed marked element no longer shifts its neighbors' patches onto the wrong element
      await page('__f.apply((d) => { d.querySelector("a[data-uruk-ab]").remove(); d.querySelector("input[data-uruk-ab]").setAttribute("value", "NewText"); })');
      check('a removed marked element is gone', 0, await page('document.querySelectorAll("a[data-uruk-ab]").length'));
      check('…and the survivor is patched, not its removed neighbor', 'NewText', await page('document.querySelector("input[data-uruk-ab]").value'));
      // a removed text element is removed, and the draft survives the patch
      await page('__f.draft().value = "Typed"; __f.quiet(50)');
      await page('__f.apply((d) => { d.querySelector("textarea[name=mirror]").remove(); })');
      check('a removed text element is removed', 1, await page('document.querySelectorAll("textarea").length'));
      check('…and the draft survives the patch', 'Typed', await page('__f.draft().value'));
    } catch (e) {
      bad('the forms fixture ran to the end', String(e && e.message || e).slice(0, 300));
    } finally {
      if (forms) {
        const log = forms.log();
        await forms.stop();
        if (/signal 11|Segmentation|failed in the host/.test(log)) bad('the fixture server stayed healthy', log.slice(0, 120));
      }
    }
  }

  // 10. typed browser boundaries: schemas, numeric decoding, and forged input
  if (!existsSync(NKBIN)) {
    console.log('  skipped the typed-boundary fixture — no compiler at ' + NKBIN);
  } else {
    let numeric = null;
    try {
      numeric = await startApp('template');
      await open(cdp, '/t/1', numeric.base);
      await page('(() => { document.querySelector("input[name=user]").value = "alice"; document.forms[0].submit(); return 1; })()');
      for (let i = 0; i < 100 && (await page('location.pathname').catch(() => '')) !== '/t/1'; i++) await sleep(50);
      for (let i = 0; i < 100 && !(await page('!!window.uruk').catch(() => false)); i++) await sleep(50);
      check('the hydration block carries action parameter schemas', [
        { name: 'name', type: 'str' }, { name: 'n', type: 'int' },
        { name: 'price', type: 'float' }, { name: 'ok', type: 'bool' },
      ], await page('uruk.data.actionSchemas.saveItem'));
      await page(`window.__numPosts = []; (() => {
        const original = window.fetch;
        window.fetch = function (url, options) {
          if (options && options.method === 'POST') window.__numPosts.push(options.body);
          return original.apply(this, arguments);
        };
      })(); 1`);
      await page(`(() => {
        document.querySelector("input[name=n]").value = "4";
        document.querySelector("input[name=price]").value = "2.75";
        document.querySelector("input[name=ok]").checked = true;
        document.querySelector("form").requestSubmit();
        return 1;
      })()`);
      for (let i = 0; i < 100 && (await page('__numPosts.length')) === 0; i++) await sleep(50);
      check('a valid numeric form sends one request', 1, await page('__numPosts.length'));
      check('numeric controls are decoded to numbers and Boolean', ['number', 4, 'number', 2.75, true, 'Ann'], await page(`(() => {
        const b = JSON.parse(__numPosts[0]);
        return [typeof b.n, b.n, typeof b.price, b.price, b.ok, b.name];
      })()`));
      const beforeInvalid = await page('__numPosts.length');
      const invalid = await page(`(async () => {
        try { await uruk.action('saveItem', { name: 'Ann', n: 'bad', price: 2.5, ok: true }); return 'resolved'; }
        catch (e) { return e.message; }
      })()`);
      check('malformed numeric input is rejected locally', true, /expected integer/.test(invalid));
      check('a local decoder failure sends no request', beforeInvalid, await page('__numPosts.length'));
      const typedString = await page(`(async () => {
        try { await uruk.action('saveItem', { name: 'Ann', n: '4', price: 2.5, ok: true }); return 'resolved'; }
        catch (e) { return e.message; }
      })()`);
      check('a numeric string outside a control is not coerced', true, /expected integer/.test(typedString));
      check('the typed-string failure also sends no request', beforeInvalid, await page('__numPosts.length'));
      const forged = await page(`fetch('/_uruk/action/saveItem?__path=%2Ft%2F1', {
        method: 'POST', credentials: 'same-origin',
        headers: { 'Content-Type': 'application/json', 'X-Uruk-CSRF': uruk.data.csrf },
        body: JSON.stringify({ __args: ['Ann', 'bad', 2.5, true], __contract: 1 })
      }).then((r) => r.status)`);
      check('a forged numeric string is rejected by the host', 400, forged);
    } catch (e) {
      bad('the typed browser boundary journey ran to the end', String(e && e.message || e).slice(0, 300));
    } finally {
      if (numeric) {
        const log = numeric.log();
        await numeric.stop();
        if (/signal 11|Segmentation|failed in the host/.test(log)) bad('the numeric fixture server stayed healthy', log.slice(0, 120));
      }
    }
  }

  // 11. exact int64 transport through the real browser runtime
  if (!existsSync(NKBIN)) {
    console.log('  skipped the i64 fixture — no compiler at ' + NKBIN);
  } else {
    let i64 = null;
    try {
      i64 = await startApp('i64');
      await open(cdp, '/notes/1', i64.base);
      await page('(() => { document.querySelector("input[name=user]").value = "alice"; document.forms[0].submit(); return 1; })()');
      for (let i = 0; i < 100 && (await page('location.pathname').catch(() => '')) !== '/notes/1'; i++) await sleep(50);
      for (let i = 0; i < 100 && !(await page('!!window.uruk').catch(() => false)); i++) await sleep(50);
      check('the i64 fixture hydrates zero as a ready value', true, await page('uruk.$("n").ready && uruk.b("n") === 0'));
      await page('window.__i64posts = []; (() => { const original = window.fetch; window.fetch = function (url, options) { if (options && options.method === "POST") window.__i64posts.push(options.body); return original.apply(this, arguments); }; })(); 1');
      await page('uruk.run(document.body, { name: "update", args: ["9007199254740993"] })');
      check('the browser sends the large integer as a tagged decimal', true, await page('__i64posts.length === 1 && __i64posts[0].includes("$i64") && __i64posts[0].includes("9007199254740993")'));
      check('hydration restores the exact integer as BigInt', '9007199254740993', await page('uruk.b("n").toString()'));
      check('the hydrated value is a BigInt and ready', true, await page('typeof uruk.b("n") === "bigint" && uruk.$("n").ready'));
      const apiText = await page('fetch("/api/notes/1").then((r) => r.text())');
      check('the API preserves every digit in the tagged representation', true, apiText.includes('"n":{"$i64":"9007199254740993"}'));
    } catch (e) {
      bad('the i64 browser round trip ran to the end', String(e && e.message || e).slice(0, 300));
    } finally {
      if (i64) {
        const log = i64.log();
        await i64.stop();
        if (/signal 11|Segmentation|failed in the host/.test(log)) bad('the i64 fixture server stayed healthy', log.slice(0, 120));
      }
    }
  }

  // 11. browser consumption of the durable SSE stream
  if (!existsSync(NKBIN)) {
    console.log('  skipped the jobs SSE fixture — no compiler at ' + NKBIN);
  } else {
    let jobs = null;
    try {
      jobs = await startApp('jobs');
      await open(cdp, '/slow', jobs.base);
      await page('(() => { document.querySelector("input[name=user]").value = "alice"; document.forms[0].submit(); return 1; })()');
      for (let i = 0; i < 100 && (await page('location.pathname').catch(() => '')) !== '/slow'; i++) await sleep(50);
      for (let i = 0; i < 100 && !(await page('!!(window.uruk && uruk.$("issues"))').catch(() => false)); i++) await sleep(50);
      check('the slow job starts with a pending binding', true, await page('uruk.$("issues").pending'));
      let delivered = false;
      for (let i = 0; i < 70; i++) {
        if (await page('uruk.b("issues") === 7')) { delivered = true; break; }
        await sleep(100);
      }
      check('SSE delivers the terminal result without a manual refresh', true, delivered);
      let rendered = false;
      for (let i = 0; i < 30; i++) {
        if (await page('document.querySelector("output").textContent.includes("7")')) { rendered = true; break; }
        await sleep(100);
      }
      check('the live patch renders the result', true, rendered);
      const cursor = await page('uruk.cursor()');
      check('the stream records a durable replay cursor', true, cursor > 0);
      await page('uruk.closeStream(); uruk.reconnectStream(); 1');
      await sleep(200);
      check('reconnect preserves the cursor', true, await page('uruk.cursor() >= ' + cursor));
    } catch (e) {
      bad('the browser SSE journey ran to the end', String(e && e.message || e).slice(0, 300));
    } finally {
      if (jobs) {
        await page('uruk.closeStream()').catch(() => {});
        const log = jobs.log();
        await jobs.stop();
        if (/signal 11|Segmentation|failed in the host/.test(log)) bad('the jobs SSE server stayed healthy', log.slice(0, 120));
      }
    }
  }

  // 12. a correction supersedes an older slow result without losing the draft
  if (!existsSync(NKBIN)) {
    console.log('  skipped the generation fixture — no compiler at ' + NKBIN);
  } else {
    let generation = null;
    try {
      generation = await startApp('generation');
      await open(cdp, '/notes/1', generation.base);
      await page('(() => { document.querySelector("input[name=user]").value = "alice"; document.forms[0].submit(); return 1; })()');
      for (let i = 0; i < 100 && (await page('location.pathname').catch(() => '')) !== '/notes/1'; i++) await sleep(50);
      for (let i = 0; i < 100 && !(await page('!!(window.uruk && document.querySelector(\'textarea[name=draft]\'))').catch(() => false)); i++) await sleep(50);
      await page(HELPERS);
      for (let i = 0; i < 100 && !(await page('uruk && uruk.$("issues") && uruk.$("issues").ready').catch(() => false)); i++) await sleep(50);
      await page('__t.draft().value = "old"; __t.submit();');
      await page('__t.idle(1)');
      let oldJob = 0;
      for (let i = 0; i < 100 && !(oldJob = await page('uruk.$("issues").job')); i++) await sleep(50);
      await page('__t.draft().value = ""; __t.submit();');
      await page('__t.idle(2)');
      let newJob = 0;
      for (let i = 0; i < 100 && !(newJob = await page('uruk.$("issues").job')); i++) await sleep(50);
      check('the correction starts a distinct job generation', true, oldJob > 0 && newJob > 0 && oldJob !== newJob);
      let settled = false;
      for (let i = 0; i < 150; i++) {
        if (await page(`uruk.$("issues").job === ${newJob} && uruk.$("issues").ready && uruk.b("issues") === 0`)) { settled = true; break; }
        await sleep(100);
      }
      check('the new generation publishes zero', true, settled);
      let oldDone = false;
      for (let i = 0; i < 150; i++) {
        const record = await page(`fetch('/_uruk/jobs/${oldJob}', { credentials: 'same-origin' }).then((r) => r.json()).catch(() => null)`);
        if (record && record.state === 'done' && record.result === 3) { oldDone = true; break; }
        await sleep(100);
      }
      check('the old generation really returned three', true, oldDone);
      await sleep(500);
      check('a late old result cannot overwrite the new zero', 0, await page('uruk.b("issues")'));
      check('the binding still names the new generation', newJob, await page('uruk.$("issues").job'));
    } catch (e) {
      bad('the stale-generation browser journey ran to the end', String(e && e.message || e).slice(0, 300));
    } finally {
      if (generation) {
        const log = generation.log();
        await generation.stop();
        if (/signal 11|Segmentation|failed in the host/.test(log)) bad('the generation fixture server stayed healthy', log.slice(0, 120));
      }
    }
  }

  if (cdp.problems.length) bad('the page ran without errors', cdp.problems.slice(0, 3).join(' | '));
  else ok('the page ran without errors (no exception, no console error)');
} catch (e) {
  bad('the run completed', String(e && e.message || e).slice(0, 300));
} finally {
  if (cdp) cdp.close();
  try {
    if (process.platform !== 'win32' && chrome.pid) process.kill(-chrome.pid, 'SIGKILL');
    else chrome.kill('SIGKILL');
  } catch { /* already gone */ }
  await new Promise((resolve) => {
    if (chrome.exitCode !== null || chrome.signalCode !== null) return resolve();
    const timer = setTimeout(() => { try { chrome.kill('SIGKILL'); } catch {} resolve(); }, 2000);
    chrome.once('exit', () => { clearTimeout(timer); resolve(); });
  });
  try {
    rmSync(profile, { recursive: true, force: true, maxRetries: 10, retryDelay: 200 });
  } catch (e) {
    // Cleanup must never fail the gate: Chrome may still have a child holding
    // the profile directory open. The temporary directory is disposable.
    console.log(`  --    browser profile cleanup skipped (${e.code || e.message})`);
  }
}
console.log(fail ? `browser: ${fail} FAIL` : 'browser: all pass');
process.exit(fail ? 1 : 0);
