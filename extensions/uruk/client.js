/* Uruk browser runtime. A page carries its data in #uruk-data (the path,
   the CSRF token, the shown values, the actions the page exposes) and its
   event bindings in data-uruk-ev attributes; this script binds them,
   sends actions as authenticated POSTs, and applies a re-rendered page in
   place — a patch changes what the action changed and never touches a
   draft. (Nmerkar-Uruk.md: "Declarative event bindings", "State after an
   action", "Optional client scripts".) */
(function () {
  'use strict';
  var BIGINT = typeof BigInt === 'function' ? BigInt : null;
  var SAFE_MIN = BIGINT ? BIGINT('-9007199254740991') : null;
  var SAFE_MAX = BIGINT ? BIGINT('9007199254740991') : null;
  var I64_MIN = BIGINT ? BIGINT('-9223372036854775808') : null;
  var I64_MAX = BIGINT ? BIGINT('9223372036854775807') : null;
  /* Uruk tags int64 values outside JavaScript's safe range as
     {"$i64":"decimal"}. Decode them recursively without losing digits. */
  function parseJSON(text) {
    return JSON.parse(text, function (key, value) {
      if (BIGINT && value && typeof value === 'object' && !Array.isArray(value)) {
        var keys = Object.keys(value);
        if (keys.length === 1 && keys[0] === '$i64' && typeof value.$i64 === 'string') {
          if (!/^-?(0|[1-9]\d*)$/.test(value.$i64)) throw new Error('uruk: invalid int64 decimal tag');
          try {
            var integer = BIGINT(value.$i64);
            if (integer < I64_MIN || integer > I64_MAX) throw new Error('uruk: int64 tag out of range');
            return integer;
          } catch (e) { throw new Error('uruk: invalid int64 tag'); }
        }
      }
      return value;
    });
  }
  function stringifyJSON(value) {
    return JSON.stringify(value, function (key, item) {
      if (typeof item === 'bigint') {
        if (item >= SAFE_MIN && item <= SAFE_MAX) return Number(item);
        return { $i64: item.toString() };
      }
      return item;
    });
  }
  function actionSchema(name) {
    return D.actionSchemas && D.actionSchemas[name] ? D.actionSchemas[name] : [];
  }
  function decodeBound(value, expected, control) {
    if (!expected) return value;
    if (expected === 'str') {
      if (typeof value !== 'string') throw new Error('uruk: expected string');
      return value;
    }
    if (expected === 'bool') {
      if (typeof value === 'boolean') return value;
      if (control && value === 'true') return true;
      if (control && value === 'false') return false;
      throw new Error('uruk: expected Boolean');
    }
    if (expected === 'int') {
      if (typeof value === 'bigint') {
        if (value < I64_MIN || value > I64_MAX) throw new Error('uruk: int64 out of range');
        return value;
      }
      if (typeof value === 'number') {
        if (!Number.isSafeInteger(value)) throw new Error('uruk: expected exact integer');
        return value;
      }
      if (!control || typeof value !== 'string' || !/^-?\d+$/.test(value)) throw new Error('uruk: expected integer');
      if (!BIGINT) {
        var small = Number(value);
        if (!Number.isSafeInteger(small)) throw new Error('uruk: integer requires BigInt');
        return small;
      }
      var integer = BIGINT(value);
      if (integer < I64_MIN || integer > I64_MAX) throw new Error('uruk: int64 out of range');
      return integer >= SAFE_MIN && integer <= SAFE_MAX ? Number(integer) : integer;
    }
    if (expected === 'float' || expected === 'number') {
      if (control && typeof value === 'string') {
        if (!/^-?(?:\d+\.?\d*|\.\d+)(?:[eE][+-]?\d+)?$/.test(value)) throw new Error('uruk: expected number');
        value = Number(value);
      }
      if (typeof value === 'bigint') value = Number(value);
      if (typeof value !== 'number' || !isFinite(value)) throw new Error('uruk: expected number');
      return value;
    }
    return value;
  }
  function decodeActionArgs(name, args, positional, controls) {
    var schema = actionSchema(name);
    if (positional) return args.map(function (value, index) {
      return decodeBound(value, schema[index] && schema[index].type, controls && controls[index]);
    });
    var decoded = {};
    Object.keys(args).forEach(function (key) {
      var field = null;
      for (var i = 0; i < schema.length; i++) if (schema[i].name === key) field = schema[i];
      decoded[key] = decodeBound(args[key], field && field.type, controls && controls[key]);
    });
    return decoded;
  }
  var block = document.getElementById('uruk-data');
  if (!block) return;
  var D;
  try { D = parseJSON(block.textContent); } catch (e) { console.error('uruk: bad data block', e); return; }
  var PATH = D.path || location.pathname;
  var CSRF = D.csrf || '';
  var streamCursor = 0;
  try { streamCursor = Number(sessionStorage.getItem('uruk:stream:' + PATH + ':' + CSRF) || 0) || 0; } catch (e) { /* storage may be disabled */ }

  /* ---- state by name: a binding's latest value, or an action's pending /
     error / reload. One namespace, as in the source: `$issues` is a binding,
     `$updateText` an action (a binding and an exposed action do not share a
     name). A binding is `ready` once a result has arrived — a present null
     is a value; pending and error are not. An action is never ready: it has
     no value, only pending and error. ---- */
  var state = {};
  var bindingListeners = {};
  var derivedBindings = {};
  var localModels = {};
  var servops = {};
  function slot(name) {
    if (!state[name]) {
      state[name] = {
        v: null, present: false, pending: false, error: null, reload: false, job: 0,
        get ready() { return this.present && !this.pending && this.error === null; }
      };
    }
    return state[name];
  }
  function bindingSnapshot(name) {
    var s = slot(name);
    return {
      value: s.v,
      present: s.present,
      pending: s.pending,
      error: s.error,
      reload: s.reload,
      job: s.job,
      ready: s.ready
    };
  }
  /* a page's data block becomes the state: every binding it shows settles
     its slot (a value — null included — pending, or an error), and one it
     no longer shows leaves nothing stale behind. Action slots (the page's
     exposed actions) keep their own pending and error. */
  function hydrate(d) {
    if (d && d.actionSchemas) D.actionSchemas = d.actionSchemas;
    if (d && d.contract !== undefined) D.contract = d.contract;
    var bindings = (d && d.bindings) || {};
    var actions = {};
    var list = (d && d.actions) || [];
    for (var i = 0; i < list.length; i++) actions[list[i]] = 1;
    Object.keys(bindings).forEach(function (name) {
      var b = bindings[name];
      var s = slot(name);
      s.present = true;
      s.job = b && b.job ? b.job : 0;
      if (b && b.pending) { s.pending = true; s.v = null; s.error = null; }
      else if (b && 'error' in b) { s.error = b.error; s.pending = false; s.v = null; }
      else { s.v = b ? b.v : null; s.pending = false; s.error = null; }
    });
    Object.keys(localModels).forEach(function (name) {
      if (!Object.prototype.hasOwnProperty.call(bindings, name)) return;
      var b = bindings[name];
      if (b && (b.pending || 'error' in b)) return;
      var m = localModels[name];
      m.committed = b ? b.v : null;
      if (!m.dirty) m.value = m.committed;
    });
    Object.keys(state).forEach(function (name) {
      if (actions[name] || derivedBindings[name] || Object.prototype.hasOwnProperty.call(bindings, name)) return;
      var s = state[name];
      s.v = null; s.present = false; s.pending = false; s.error = null; s.reload = false; s.job = 0;
    });
    installServops();
  }
  hydrate(D);
  var listeners = [];
  function emit() {
    Object.keys(derivedBindings).forEach(recomputeDerived);
    listeners.forEach(function (f) { try { f(); } catch (e) { console.error(e); } });
    Object.keys(bindingListeners).forEach(function (name) {
      (bindingListeners[name] || []).slice().forEach(function (entry) {
        var current = stringifyJSON(bindingSnapshot(name));
        if (current === entry.previous) return;
        entry.previous = current;
        try { entry.callback(bindingSnapshot(name)); } catch (e) { console.error(e); }
      });
    });
  }
  function onChange(f) { listeners.push(f); }
  function onBinding(name, callback) {
    var entry = { callback: callback, previous: stringifyJSON(bindingSnapshot(name)) };
    (bindingListeners[name] || (bindingListeners[name] = [])).push(entry);
    try { callback(bindingSnapshot(name)); } catch (e) { console.error(e); }
    return function () {
      var list = bindingListeners[name] || [];
      var index = list.indexOf(entry);
      if (index >= 0) list.splice(index, 1);
    };
  }
  function recomputeDerived(name) {
    var d = derivedBindings[name];
    if (!d) return;
    var args = [], pending = false, error = null;
    d.dependencies.forEach(function (dependency) {
      var s = slot(dependency);
      if (s.error && !error) error = s.error;
      if (s.pending || !s.present) pending = true;
      args.push(s.v);
    });
    var s = slot(name);
    s.present = true;
    s.job = 0;
    s.reload = false;
    if (error) {
      s.v = null; s.pending = false; s.error = error;
    } else if (pending) {
      s.v = null; s.pending = true; s.error = null;
    } else {
      try {
        s.v = d.compute.apply(null, args);
        s.pending = false; s.error = null;
      } catch (e) {
        s.v = null; s.pending = false; s.error = e.message || String(e);
      }
    }
  }
  function derived(name, dependencies, compute) {
    if (!Array.isArray(dependencies) || typeof compute !== 'function') {
      throw new Error('uruk: derived expects a dependency list and a function');
    }
    derivedBindings[name] = { dependencies: dependencies.slice(), compute: compute };
    recomputeDerived(name);
    emit();
    return function () {
      delete derivedBindings[name];
      var s = slot(name);
      s.v = null; s.present = false; s.pending = false; s.error = null; s.reload = false; s.job = 0;
      emit();
    };
  }
  function model(name, initialValue) {
    if (localModels[name]) return localModels[name].api;
    var m = { value: initialValue, committed: initialValue, dirty: false, api: null };
    var initialSlot = slot(name);
    if (!initialSlot.present) {
      initialSlot.v = initialValue;
      initialSlot.present = true;
    }
    m.api = {
      get: function () { return m.value; },
      set: function (value) {
        m.value = value;
        m.dirty = true;
        var s = slot(name);
        s.v = value;
        s.present = true;
        s.pending = false;
        s.error = null;
        s.edit = (s.edit || 0) + 1;
        emit();
      },
      committed: function () { return m.committed; },
      commit: function () {
        m.committed = m.value;
        m.dirty = false;
        var s = slot(name);
        s.v = m.value;
        s.present = true;
        s.pending = false;
        s.error = null;
        emit();
      },
      reset: function () {
        m.value = m.committed;
        m.dirty = false;
        var s = slot(name);
        s.v = m.value;
        s.present = true;
        s.pending = false;
        s.error = null;
        s.edit = (s.edit || 0) + 1;
        emit();
      }
    };
    localModels[name] = m;
    return m.api;
  }
  function optimistic(name, value, action) {
    var s = slot(name);
    var previous = bindingSnapshot(name);
    var edit = (s.edit || 0) + 1;
    s.edit = edit;
    s.v = value;
    s.present = true;
    s.pending = true;
    s.error = null;
    s.reload = false;
    emit();
    return Promise.resolve().then(action).then(function (result) {
      s.pending = false;
      emit();
      return result;
    }).catch(function (e) {
      if (s.edit === edit) {
        s.v = previous.value;
        s.present = previous.present;
        s.pending = previous.pending;
        s.error = previous.error;
        s.reload = previous.reload;
        s.job = previous.job;
      }
      s.pending = false;
      if (!s.error) s.error = e.message || 'failed';
      emit();
      throw e;
    });
  }
  function normalizeServopArgs(name, args) {
    if (Array.isArray(args)) return args;
    var schema = D.actionSchemas && D.actionSchemas[name];
    if (!schema) return args || {};
    var out = {};
    if (args && typeof args === 'object') {
      schema.forEach(function (field) {
        if (Object.prototype.hasOwnProperty.call(args, field.name)) out[field.name] = args[field.name];
      });
    }
    return out;
  }
  function installServops() {
    var names = {};
    (D.actions || []).forEach(function (name) { names[name] = true; });
    Object.keys(D.actionSchemas || {}).forEach(function (name) { names[name] = true; });
    Object.keys(names).forEach(function (name) {
      if (servops[name]) return;
      servops[name] = function (args) {
        return call(name, normalizeServopArgs(name, args));
      };
    });
  }

  /* ---- durable job event stream ---- */
  var streamSource = null, streamTimer = null, streamRefreshPending = false;
  function refreshStreamPage() {
    if (streamRefreshPending || !window.uruk || !window.uruk.refresh) return;
    streamRefreshPending = true;
    Promise.resolve(window.uruk.refresh()).catch(function () { /* keep the current page */ }).finally(function () {
      streamRefreshPending = false;
    });
  }
  function handleStreamEvent(ev) {
    var d;
    try { d = parseJSON(ev.data); } catch (e) { return; }
    if (d && d.contract !== undefined && Number(d.contract) !== Number(D.contract || 1)) {
      /* the server has moved to a newer contract: get a fresh page rather
         than applying an incompatible patch */
      refreshStreamPage();
      return;
    }
    var id = Number(ev.lastEventId || (d && d.id) || streamCursor);
    if (id > streamCursor) {
      streamCursor = id;
      try { sessionStorage.setItem('uruk:stream:' + PATH + ':' + CSRF, String(streamCursor)); } catch (e) { /* ignore */ }
    }
    if (!d || !d.binding || !d.job) return;
    var s = slot(d.binding);
    if (s.job && s.job !== d.job) {
      /* A new submission is a new generation and must be accepted.  Other
         events from an older job are stale and cannot overwrite it. */
      if (d.event !== 'submitted') return;
      s.present = true;
      s.job = d.job;
      s.pending = true;
      s.error = null;
      s.v = null;
      emit();
      return;
    }
    s.present = true;
    s.job = d.job;
    if (d.status === 'done') {
      s.pending = false; s.error = null; s.v = d.result === undefined ? null : d.result;
    } else if (d.status === 'failed' || d.status === 'cancelled') {
      s.pending = false; s.error = d.error || d.status; s.v = null;
    } else {
      s.pending = true; s.error = null; s.v = null;
    }
    emit();
    if (d.status === 'done' || d.status === 'failed' || d.status === 'cancelled') refreshStreamPage();
  }
  function connectStream() {
    if (!D.csrf || !window.EventSource) return;
    if (streamSource) streamSource.close();
    var source = new EventSource('/_uruk/stream?cursor=' + encodeURIComponent(streamCursor) + '&__path=' + encodeURIComponent(PATH));
    streamSource = source;
    source.addEventListener('job', handleStreamEvent);
    source.onerror = function () {
      source.close();
      if (streamSource === source) streamSource = null;
      if (!streamTimer) streamTimer = setTimeout(function () { streamTimer = null; connectStream(); }, 1000);
    };
  }
  function all(selector, root) { return Array.prototype.slice.call((root || document).querySelectorAll(selector)); }

  /* ---- actions: authenticated POSTs; the promise resolves once the
     server has committed the change and the page shows it ---- */
  function post(name, args, positional, controls) {
    var st = slot(name);
    try {
      args = decodeActionArgs(name, args, positional, controls);
    } catch (e) {
      st.pending = false;
      st.error = e.message;
      st.reload = false;
      emit();
      document.dispatchEvent(new CustomEvent('uruk:error', { detail: { action: name, error: st.error, status: 400 } }));
      return Promise.reject(e);
    }
    /* `args` is an object of named fields (a form) or, with `positional`, a
       list in the action's declared order (an explicit call) */
    var body = positional ? { __args: args } : { __order: Object.keys(args) };
    body.__contract = D.contract || 1;
    if (!positional) Object.keys(args).forEach(function (k) { body[k] = args[k]; });
    st.pending = true;
    st.error = null;
    st.reload = false;
    emit();
    return fetch('/_uruk/action/' + encodeURIComponent(name) + '?__path=' + encodeURIComponent(PATH), {
      method: 'POST',
      credentials: 'same-origin',
      headers: { 'Content-Type': 'application/json', 'X-Uruk-CSRF': CSRF, Accept: 'application/json' },
      body: stringifyJSON(body)
    }).then(function (res) {
      return res.text().then(function (text) {
        try { return parseJSON(text); } catch (e) {
          return { ok: false, error: 'the server answered ' + res.status };
        }
      }).then(function (r) {
        r._status = res.status;
        if (r.contract !== undefined && Number(r.contract) !== Number(D.contract || 1)) {
          /* ask for a fresh page rather than applying an incompatible patch */
          r.reload = true;
        }
        return r;
      });
    }).then(function (r) {
      st.pending = false;
      if (!r.ok) {
        /* a conflict (409) or a write the page never showed (428): nothing was committed, and the draft stays for its author */
        st.error = r.error || 'failed';
        st.reload = r._status === 409 || r._status === 428;
        document.dispatchEvent(new CustomEvent('uruk:error', { detail: { action: name, error: st.error, status: r._status } }));
        throw new Error(st.error);
      }
      if (r.reload) { location.reload(); return r; }
      /* apply() settles the state and notifies; the emit covers a page with no markup to apply */
      if (r.html) { apply(new DOMParser().parseFromString(r.html, 'text/html')); return r; }
      emit();
      return r;
    }).catch(function (e) {
      st.pending = false;
      if (!st.error) st.error = 'network';
      emit();
      throw e;
    });
  }
  function call(name, args) {
    if (args && Array.isArray(args)) return post(name, args, true, null);
    return post(name, args || {}, false, null);
  }

  /* ---- an action expression: `name`, `name('lit', 3, $value, $checked, binding)` ---- */
  function parseAction(text) {
    var m = /^\s*([A-Za-z_]\w*)\s*(?:\((.*)\))?\s*$/.exec(text);
    if (!m) return null;
    return { name: m[1], args: m[2] ? splitArgs(m[2]) : [] };
  }
  function splitArgs(text) {
    var out = [], cur = '', q = null, depth = 0;
    for (var i = 0; i < text.length; i++) {
      var c = text[i];
      if (q) { cur += c; if (c === q) q = null; continue; }
      if (c === "'" || c === '"') { q = c; cur += c; continue; }
      if (c === '(' || c === '[') depth++;
      if (c === ')' || c === ']') depth--;
      if (c === ',' && depth === 0) { out.push(cur.trim()); cur = ''; continue; }
      cur += c;
    }
    if (cur.trim()) out.push(cur.trim());
    return out;
  }
  function argValue(text, el) {
    var t = text.trim();
    if (t === '$value') return el.value;
    if (t === '$checked') return el.checked;
    if ((t[0] === "'" && t[t.length - 1] === "'") || (t[0] === '"' && t[t.length - 1] === '"')) return t.slice(1, -1);
    if (/^-?\d+$/.test(t)) {
      if (BIGINT) {
        var integer = BIGINT(t);
        return integer >= SAFE_MIN && integer <= SAFE_MAX ? Number(integer) : integer;
      }
      return parseInt(t, 10);
    }
    if (/^-?\d*\.\d+$/.test(t)) return parseFloat(t);
    if (t === 'true') return true;
    if (t === 'false') return false;
    if (t === 'null') return null;
    if (state[t]) return state[t].v; /* a binding */
    return undefined;
  }

  /* ---- forms ---- */
  function fields(form) {
    return all('[name]', form).filter(function (el) {
      return el.name && !/^__/.test(el.name) && !el.disabled && el.type !== 'button' && el.type !== 'submit' && el.type !== 'reset';
    });
  }
  function valueOf(el) {
    return el.type === 'checkbox' ? el.checked : el.value;
  }
  function snapshot(form) {
    var s = {};
    fields(form).forEach(function (el) { s[el.name] = valueOf(el); });
    return stringifyJSON(s);
  }
  function markError(el, message, reload) {
    var target = el.tagName === 'FORM' ? el : el.form || el;
    target.setAttribute('data-uruk-error', message);
    if (reload) target.setAttribute('data-uruk-reload', '');
  }
  function clearError(el) {
    var target = el.tagName === 'FORM' ? el : el.form || el;
    target.removeAttribute('data-uruk-error');
    target.removeAttribute('data-uruk-reload');
  }

  /* ---- running an action from an event ---- */
  var inflight = {};
  function run(el, action) {
    var form = el.tagName === 'FORM' ? el : el.form;
    var args = {};
    var positional = false;
    var sent = null;
    var ownsPending = false;
    var controls = null;
    if (action.args.length) {
      /* an explicit call: arguments in the action's declared order.  Only
         a numeric control's $value is a form string; a literal or an
         arbitrary script value keeps its JSON type. */
      args = action.args.map(function (a) { return argValue(a, el); });
      controls = action.args.map(function (a) {
        return a === '$value' && (el.type === 'number' || el.type === 'range');
      });
      positional = true;
    } else if (form && (el.tagName === 'FORM' || el.type === 'submit')) {
      /* while any save of this form is in flight, a new submission of that
         form is suppressed — whatever its fields hold: the newer draft
         stays for its author, and the response will not touch it */
      if (form.__urukPending) return Promise.resolve({ ok: true, skipped: true, pending: true });
      /* built-in validation: an invalid form is never posted; the browser
         is asked to say why (a novalidate form, or a scripted submit, lands
         here — the browser's own gating covers the rest) */
      if (typeof form.checkValidity === 'function' && !form.checkValidity()) {
        if (typeof form.reportValidity === 'function') form.reportValidity();
        return Promise.resolve({ ok: true, skipped: true, invalid: true });
      }
      /* a form submission: its named fields, by name. One whose fields still
         hold their committed values has nothing to save. */
      sent = snapshot(form);
      if (sent === form.__urukCommitted) return Promise.resolve({ ok: true, skipped: true });
      controls = {};
      fields(form).forEach(function (f) {
        args[f.name] = valueOf(f);
        controls[f.name] = f.type === 'number' || f.type === 'range';
      });
      form.__urukPending = true;
      ownsPending = true;
    }
    var key = (sent || '') + '|' + stringifyJSON(args);
    if (inflight[key]) return inflight[key];
    var buttons = form ? all('button, input[type=submit]', form) : [];
    buttons.forEach(function (b) { b.disabled = true; });
    el.setAttribute('data-uruk-pending', '');
    clearError(el);
    var p = post(action.name, args, positional, controls).then(function (r) {
      /* what was sent is what was committed — not what the fields hold now */
      if (sent !== null) form.__urukCommitted = sent;
      return r;
    }).catch(function (e) {
      markError(el, slot(action.name).error || 'failed', slot(action.name).reload);
      throw e;
    }).finally(function () {
      delete inflight[key];
      if (ownsPending) form.__urukPending = false;
      buttons.forEach(function (b) { b.disabled = false; });
      el.removeAttribute('data-uruk-pending');
    });
    inflight[key] = p;
    return p;
  }

  /* ---- event bindings ---- */
  /* bound once per element: a patch may bind elements it inserts, and an
     element that is patched in place keeps the listener it already has */
  function bindElement(el) {
    if (el.__urukBound) return;
    el.__urukBound = true;
    var evs;
    try { evs = parseJSON(el.getAttribute('data-uruk-ev')); } catch (e) { evs = null; }
    /* the attribute is a list of [event, action-expression] pairs; anything else is not bound, and said so */
    if (!Array.isArray(evs) || !evs.every(function (p) { return Array.isArray(p) && p.length === 2 && typeof p[0] === 'string' && typeof p[1] === 'string'; })) {
      console.error('uruk: bad event binding', el.getAttribute('data-uruk-ev'), el);
      return;
    }
    /* a button with a click action inside a form is not a submit button */
    if (el.tagName === 'BUTTON' && !el.hasAttribute('type') && evs.some(function (e) { return e[0] === 'click'; })) el.type = 'button';
    evs.forEach(function (pair) {
      var action = parseAction(pair[1]);
      if (!action) { console.error('uruk: bad action binding', pair[1]); return; }
      el.addEventListener(pair[0], function (event) {
        if (pair[0] === 'submit') event.preventDefault();
        run(el, action).catch(function () { /* reported through the state and uruk:error */ });
      });
    });
  }
  function bind() {
    all('[data-uruk-ev]').forEach(bindElement);
    all('[data-uruk-t]').forEach(function (el) {
      if (el.__urukCommitted === undefined) el.__urukCommitted = el.tagName === 'TEXTAREA' ? el.value : el.textContent;
    });
    all('form').forEach(function (form) {
      if (form.__urukCommitted === undefined) form.__urukCommitted = snapshot(form);
    });
  }

  /* ---- applying a re-rendered page in place ---- */
  /* Every marked element carries a stable expression key: data-uruk-b (an
     interpolation), data-uruk-t (a text element's content), data-uruk-ab
     (interpolated attributes), data-uruk-ev (the event bindings). The live
     page and the fresh one are reconciled by those keys — in document order
     within a key, so an element that appears twice is still matched to its
     own — never by position across the page: a matched element is patched
     in place (never swapped, so its listeners stay), an element the fresh
     page no longer has is removed, and a new one is inserted where its
     neighbors put it and then bound, once. A text element (a textarea) is
     replaced only while it still holds its committed value — a draft is
     never touched. Unmarked structure is the template's own and is patched
     as text, never inserted or removed; a patch never inserts a script or
     a style. */
  function dataOf(root) {
    var b = root.getElementById ? root.getElementById('uruk-data') : null;
    if (!b) return null;
    try { return parseJSON(b.textContent); } catch (e) { return null; }
  }
  function kids(node) { return Array.prototype.slice.call(node.childNodes); }
  function isTextel(el) { var t = el.tagName; return t === 'TEXTAREA' || t === 'TITLE' || t === 'OPTION'; }
  function isRaw(el) { var t = el.tagName; return t === 'SCRIPT' || t === 'STYLE'; }
  function keyOf(el) {
    if (el.nodeType !== 1) return null;
    var k = '';
    if (el.hasAttribute('data-uruk-b')) k += 'b' + el.getAttribute('data-uruk-b');
    if (el.hasAttribute('data-uruk-t')) k += 't' + el.getAttribute('data-uruk-t');
    if (el.hasAttribute('data-uruk-ab')) k += 'a' + el.getAttribute('data-uruk-ab');
    if (el.hasAttribute('data-uruk-ev')) k += 'e' + el.getAttribute('data-uruk-ev');
    return k || null;
  }
  /* the marked attributes of a matched pair: the fresh values of the
     attributes the key stands for, and a pending span's flag */
  function patchMarked(live, fresh) {
    var ab = live.getAttribute('data-uruk-ab');
    if (ab !== null) {
      ab.split(',').forEach(function (pair) {
        var eq = pair.indexOf('=');
        if (eq <= 0) return;
        var name = pair.slice(0, eq);
        if (fresh.hasAttribute(name)) live.setAttribute(name, fresh.getAttribute(name));
      });
    }
    if (live.hasAttribute('data-uruk-b')) {
      if (fresh.hasAttribute('data-uruk-p')) live.setAttribute('data-uruk-p', '1');
      else live.removeAttribute('data-uruk-p');
    }
  }
  /* a matched pair of elements: patch what is marked, keep a draft, and
     reconcile the children the same way */
  function reconcileEl(live, fresh) {
    patchMarked(live, fresh);
    /* An interpolation span's content is text/markup owned by the fresh
       render. In particular, an empty pending span has no text node for the
       generic child reconciler to update. Replace only its children; the
       span and its own listeners stay in place, and bind() covers new kids. */
    if (live.hasAttribute('data-uruk-b') && fresh.hasAttribute('data-uruk-b') && live.innerHTML !== fresh.innerHTML) {
      live.innerHTML = fresh.innerHTML;
    }
    if (isTextel(live)) {
      /* a text element's content is text: replaced only while it still
         holds its committed value; the fresh value is the new committed
         one either way */
      var val = fresh.textContent;
      var cur = live.tagName === 'TEXTAREA' ? live.value : live.textContent;
      if (cur === live.__urukCommitted) {
        if (live.tagName === 'TEXTAREA') live.value = val;
        else live.textContent = val;
      }
      live.__urukCommitted = val;
      return;
    }
    if (isRaw(live)) return; /* script and style content is not markup */
    reconcileKids(live, fresh);
  }
  /* the children of a matched pair: keyed children are matched by
     expression key (in order within a key), unkeyed children positionally
     by kind; a live keyed child with no fresh counterpart is removed, a
     fresh keyed child with no live counterpart is inserted before the next
     matched child (or at the end) */
  function reconcileKids(liveParent, freshParent) {
    var lk = kids(liveParent), fk = kids(freshParent);
    var liveQ = {}, freshQ = {};
    var i, k;
    for (i = 0; i < lk.length; i++) {
      k = keyOf(lk[i]);
      if (k === null) continue;
      (liveQ[k] = liveQ[k] || []).push(lk[i]);
    }
    for (i = 0; i < fk.length; i++) {
      k = keyOf(fk[i]);
      if (k === null) continue;
      (freshQ[k] = freshQ[k] || []).push(fk[i]);
    }
    var partner = new Map(); /* fresh child → live child (or null: insert) */
    Object.keys(freshQ).forEach(function (k) {
      var fl = freshQ[k], ll = liveQ[k] || [];
      fl.forEach(function (fn, idx) { partner.set(fn, idx < ll.length ? ll[idx] : null); });
    });
    /* removals first: an anchored insert never lands next to a node on its way out */
    Object.keys(liveQ).forEach(function (k) {
      var ll = liveQ[k], n = (freshQ[k] || []).length;
      for (var idx = n; idx < ll.length; idx++) {
        var gone = ll[idx];
        if (gone.parentNode) gone.parentNode.removeChild(gone);
      }
    });
    var pendingInserts = [];
    function flush(anchor) {
      pendingInserts.forEach(function (fn) {
        if (isRaw(fn)) return; /* a patch never inserts an executable script (or a style) */
        var node = document.importNode(fn, true);
        if (anchor && anchor.parentNode === liveParent) liveParent.insertBefore(node, anchor);
        else liveParent.appendChild(node);
      });
      pendingInserts.length = 0;
    }
    var up = 0; /* the unkeyed live children, in order */
    fk.forEach(function (fn) {
      var k = keyOf(fn);
      var pn = null;
      if (k !== null) {
        pn = partner.get(fn) || null;
      } else {
        while (up < lk.length && keyOf(lk[up]) !== null) up++;
        if (up < lk.length) {
          var ln = lk[up];
          up++;
          if (ln.nodeType === fn.nodeType && (fn.nodeType !== 1 || ln.tagName === fn.tagName)) pn = ln;
        }
      }
      if (pn) {
        flush(pn);
        if (pn.nodeType === 1 && fn.nodeType === 1) reconcileEl(pn, fn);
        else if (pn.nodeType === 3 && fn.nodeType === 3 && pn.nodeValue !== fn.nodeValue) pn.nodeValue = fn.nodeValue;
      } else if (k !== null) {
        pendingInserts.push(fn); /* only keyed children are inserted; unmarked structure is the template's */
      }
    });
    flush(null);
  }
  function apply(root) {
    if (!root || !root.documentElement) return;
    var d = dataOf(root);
    if (d) hydrate(d);
    reconcileEl(document.documentElement, root.documentElement);
    /* elements a patch inserted are bound now; those already bound keep
       their single listener */
    bind();
    emit();
  }

  /* ---- the public face for scripts ---- */
  var publicApi = window.uruk || {};
  Object.assign(publicApi, {
    data: D,
    path: PATH,
    b: function (name) { return state[name] ? state[name].v : undefined; },
    $: function (name) { return slot(name); },
    action: call,
    run: run,
    onChange: onChange,
    onBinding: onBinding,
    derived: derived,
    model: model,
    optimistic: optimistic,
    pending: function (name) { return slot(name).pending; },
    error: function (name) { return slot(name).error; },
    ready: function (name) { return slot(name).ready; },
    servops: servops,
    apply: apply,
    /* the page as the server holds it now, applied in place (after a conflict) */
    refresh: function () {
      return fetch(PATH, { credentials: 'same-origin' }).then(function (r) { return r.text(); }).then(function (html) { apply(new DOMParser().parseFromString(html, 'text/html')); });
    },
    closeStream: function () {
      if (streamSource) { streamSource.close(); streamSource = null; }
      if (streamTimer) { clearTimeout(streamTimer); streamTimer = null; }
    },
    cursor: function () { return streamCursor; },
    reconnectStream: connectStream
  });
  if (window.__NK_CLIENT) {
    Object.keys(window.__NK_CLIENT).forEach(function (name) {
      if (!(name in publicApi)) publicApi[name] = window.__NK_CLIENT[name];
    });
  }
  window.uruk = publicApi;
  connectStream();
  if (document.readyState === 'loading') document.addEventListener('DOMContentLoaded', bind);
  else bind();
})();
