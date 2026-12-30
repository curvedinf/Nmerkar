'use strict';

// Pure Nmerkar label scanner used by the semantic-token provider.
//
// TextMate grammars are line-local and cannot tell a bare label reference
// (`5 body for`, `advanceFlip action`) from a variable load. This scanner
// reads the whole document in either encoding, collects label definitions
// (excluding method labels, which live in a type namespace), and returns the
// ranges of bare references to those labels plus label parameter declarations.

const WS = /\s/;
const IDENT = /^[A-Za-z][A-Za-z0-9_]*$/;
const LABEL_DEF = /^([A-Za-z][A-Za-z0-9_]*):$/;
const PARAM = /^([A-Za-z][A-Za-z0-9_]*)!$/;

function lineStartsOf(source) {
  const starts = [0];
  for (let i = 0; i < source.length; i++) {
    if (source.charCodeAt(i) === 10) starts.push(i + 1);
  }
  return starts;
}

function positionAt(starts, offset) {
  let lo = 0;
  let hi = starts.length - 1;
  while (lo < hi) {
    const mid = (lo + hi + 1) >> 1;
    if (starts[mid] <= offset) lo = mid;
    else hi = mid - 1;
  }
  return { line: lo, character: offset - starts[lo] };
}

function finish(ranges, starts) {
  const seen = new Set();
  const out = [];
  for (const r of ranges) {
    if (r.end <= r.start) continue;
    const key = r.start + ':' + r.end + ':' + r.kind;
    if (seen.has(key)) continue;
    seen.add(key);
    const pos = positionAt(starts, r.start);
    out.push({
      line: pos.line,
      character: pos.character,
      length: r.end - r.start,
      kind: r.kind,
    });
  }
  out.sort((a, b) => a.line - b.line || a.character - b.character || a.length - b.length);
  return out;
}

function isDense(source) {
  for (const ch of source) {
    if (ch.codePointAt(0) >= 0x13000) return true;
  }
  return false;
}

function scanTextTokens(source) {
  const tokens = [];
  const n = source.length;
  let i = 0;
  while (i < n) {
    const c = source[i];
    if (WS.test(c)) {
      i++;
      continue;
    }
    if (c === ';') {
      while (i < n && source[i] !== '\n') i++;
      continue;
    }
    if (c === '"') {
      i++;
      while (i < n) {
        if (source[i] === '\\') {
          i += 2;
          continue;
        }
        const d = source[i];
        i++;
        if (d === '"') break;
      }
      continue;
    }
    if (c === '[' || c === ']' || c === '{' || c === '}') {
      i++;
      continue;
    }
    const start = i;
    while (i < n) {
      const d = source[i];
      if (WS.test(d) || d === '[' || d === ']' || d === '{' || d === '}' || d === ';') break;
      i++;
    }
    if (i === start) {
      i++;
      continue;
    }
    tokens.push({ start, end: i, text: source.slice(start, i) });
  }
  return tokens;
}

function collectText(source, data, starts) {
  const reserved = new Set(data.reserved || []);
  const tokens = scanTextTokens(source);
  const labels = new Set();

  for (let k = 0; k < tokens.length; k++) {
    const t = tokens[k];
    const m = LABEL_DEF.exec(t.text);
    if (!m) continue;
    const name = m[1];
    if (name === 'entry') continue;
    const prev = k > 0 ? tokens[k - 1].text : '';
    const isMethod = /^@[A-Za-z][A-Za-z0-9_]*$/.test(prev);
    t.isLabelDef = true;
    t.isMethod = isMethod;
    if (!isMethod && !reserved.has(name)) labels.add(name);
  }

  const paramDecls = [];
  const shadows = [];
  for (let k = 0; k < tokens.length; k++) {
    const t = tokens[k];
    if (!t.isLabelDef) continue;
    const params = new Set();
    let j = k + 1;
    while (j < tokens.length) {
      const p = tokens[j];
      if (p.text === '_!') {
        j++;
        continue;
      }
      const m = PARAM.exec(p.text);
      if (!m) break;
      params.add(m[1]);
      paramDecls.push({ start: p.start, end: p.start + m[1].length, kind: 'parameter' });
      j++;
    }
    if (params.size === 0) continue;
    let end = tokens.length;
    let anonDepth = 0;
    for (let m = k + 1; m < tokens.length; m++) {
      const tk = tokens[m];
      if (tk.isLabelDef) {
        end = m;
        break;
      }
      if (tk.text === ':' || tk.text === "':") {
        anonDepth++;
        continue;
      }
      if (tk.text === 'ret') {
        if (anonDepth > 0) {
          anonDepth--;
          continue;
        }
        let lineEnd = source.indexOf('\n', tk.start);
        if (lineEnd === -1) lineEnd = source.length;
        let q = m + 1;
        while (q < tokens.length && tokens[q].start < lineEnd) q++;
        end = q;
        break;
      }
    }
    shadows.push({ from: k + 1, to: end, params });
  }

  const ranges = paramDecls.slice();
  for (let idx = 0; idx < tokens.length; idx++) {
    const t = tokens[idx];
    if (!IDENT.test(t.text)) continue;
    let shadow = null;
    for (const s of shadows) {
      if (idx >= s.from && idx < s.to) {
        shadow = s.params;
        break;
      }
    }
    if (shadow && shadow.has(t.text)) {
      ranges.push({ start: t.start, end: t.end, kind: 'parameter' });
    } else if (labels.has(t.text)) {
      ranges.push({ start: t.start, end: t.end, kind: 'function' });
    }
  }
  return finish(ranges, starts);
}

function collectDense(source, data, starts) {
  const vset = new Set();
  for (const cp of data.vSpace || []) vset.add(String.fromCodePoint(cp));
  const glyphs = data.glyphs || {};
  const labelDefGlyph = glyphs.labelDef;
  const methodGlyph = glyphs.method || '';
  const setvGlyph = glyphs.setv;
  const retGlyph = glyphs.ret || '';
  const anonGlyph = glyphs.anonDef || '';
  const callGlyph = glyphs.call || '';
  const reserved = new Set(data.reserved || []);
  const tokens = [];
  const n = source.length;
  let i = 0;
  let pendingMethod = false;
  let expectMethodLabel = false;

  const chAt = (off) => {
    if (off >= n) return { ch: '', cp: -1, len: 0 };
    const cp = source.codePointAt(off);
    return { ch: String.fromCodePoint(cp), cp, len: cp > 0xffff ? 2 : 1 };
  };

  while (i < n) {
    const { ch, cp, len } = chAt(i);
    if (WS.test(ch)) {
      i += len;
      continue;
    }
    if (ch === ';') {
      while (i < n && source[i] !== '\n') i++;
      continue;
    }
    if (ch === '"') {
      i++;
      while (i < n) {
        if (source[i] === '\\') {
          i += 2;
          continue;
        }
        const d = source[i];
        i++;
        if (d === '"') break;
      }
      continue;
    }
    if (vset.has(ch)) {
      const start = i;
      let end = i;
      while (end < n) {
        const c2 = source.codePointAt(end);
        const ch2 = String.fromCodePoint(c2);
        if (!vset.has(ch2)) break;
        end += c2 > 0xffff ? 2 : 1;
      }
      const text = source.slice(start, end);
      let j = end;
      while (j < n) {
        const c3 = source.codePointAt(j);
        const ch3 = String.fromCodePoint(c3);
        if (!WS.test(ch3)) break;
        j += c3 > 0xffff ? 2 : 1;
      }
      const next = j < n ? chAt(j).ch : '';
      let kind = 'plain';
      if (next === labelDefGlyph) kind = 'labelDef';
      else if (next === '!' || next === setvGlyph) kind = 'store';
      else if (next === '#') kind = 'destr';
      else if (next === '+') {
        const after = j + 1 < n ? source[j + 1] : '';
        if (after === '+' || after === '=') kind = 'assign';
      }
      const tok = { start, end, text, kind };
      if (kind === 'labelDef') {
        pendingMethod = false;
        if (expectMethodLabel) {
          tok.isMethod = true;
          expectMethodLabel = false;
        } else {
          tok.isLabelDef = true;
        }
      } else {
        if (pendingMethod) pendingMethod = false;
        if (expectMethodLabel) expectMethodLabel = false;
      }
      tokens.push(tok);
      if (kind === 'labelDef') {
        i = j + labelDefGlyph.length;
      } else if (kind === 'store') {
        i = j + (next === '!' ? 1 : setvGlyph.length);
      } else if (kind === 'destr') {
        let q = j + 1;
        if (q < n && /[A-Za-z_]/.test(source[q])) {
          q++;
          while (q < n && /[A-Za-z0-9_]/.test(source[q])) q++;
        }
        i = q;
      } else if (kind === 'assign') {
        i = j + 2;
      } else {
        i = end;
      }
      continue;
    }
    if (methodGlyph && ch === methodGlyph) {
      pendingMethod = true;
      expectMethodLabel = false;
      i += len;
      continue;
    }
    if (anonGlyph && ch === anonGlyph) {
      if (pendingMethod) pendingMethod = false;
      if (expectMethodLabel) expectMethodLabel = false;
      tokens.push({ start: i, end: i + len, text: ':', kind: 'anon' });
      i += len;
      continue;
    }
    if (callGlyph && ch === callGlyph) {
      if (pendingMethod) pendingMethod = false;
      if (expectMethodLabel) expectMethodLabel = false;
      let j = i + len;
      while (j < n) {
        const cw = chAt(j);
        if (!WS.test(cw.ch)) break;
        j += cw.len;
      }
      if (anonGlyph && j < n && chAt(j).ch === anonGlyph) {
        const alen = chAt(j).len;
        tokens.push({ start: i, end: j + alen, text: "':", kind: 'anon' });
        i = j + alen;
        continue;
      }
      i += len;
      continue;
    }
    if (retGlyph && ch === retGlyph) {
      if (pendingMethod) pendingMethod = false;
      if (expectMethodLabel) expectMethodLabel = false;
      tokens.push({ start: i, end: i + len, text: 'ret', kind: 'ret' });
      i += len;
      continue;
    }
    if (cp < 128) {
      const start = i;
      while (i < n && source.charCodeAt(i) < 128) {
        const c = source[i];
        if (WS.test(c) || c === '{' || c === '}' || c === '[' || c === ']' || c === ';' || c === '"') break;
        i++;
      }
      if (i === start) {
        i++;
        continue;
      }
      const text = source.slice(start, i);
      const tok = { start, end: i, text, kind: 'ascii' };
      if (pendingMethod) {
        if (IDENT.test(text)) {
          // 🔧Type: the next label definition is the method label.
          pendingMethod = false;
          expectMethodLabel = true;
          tokens.push(tok);
          continue;
        }
        if (text !== '{' && text !== '}') {
          pendingMethod = false;
          expectMethodLabel = false;
        }
      }
      const m = LABEL_DEF.exec(text);
      if (m) {
        tok.isLabelDef = true;
        if (expectMethodLabel) {
          tok.isMethod = true;
          expectMethodLabel = false;
        } else if (!reserved.has(m[1])) {
          tok.labelName = m[1];
        }
        tokens.push(tok);
        continue;
      }
      if (expectMethodLabel) expectMethodLabel = false;
      tokens.push(tok);
      continue;
    }
    if (pendingMethod) pendingMethod = false;
    if (expectMethodLabel) expectMethodLabel = false;
    i += len;
  }

  const labels = new Set();
  for (const t of tokens) {
    if (!t.isLabelDef || t.isMethod) continue;
    if (t.labelName) labels.add(t.labelName);
    else if (t.kind === 'labelDef' && !reserved.has(t.text)) labels.add(t.text);
  }

  const paramDecls = [];
  const shadows = [];
  for (let k = 0; k < tokens.length; k++) {
    const t = tokens[k];
    if (!t.isLabelDef) continue;
    const params = new Set();
    let j = k + 1;
    while (j < tokens.length) {
      const p = tokens[j];
      if (p.kind === 'ascii' && p.text === '_!') {
        j++;
        continue;
      }
      if (p.kind !== 'store') break;
      params.add(p.text);
      paramDecls.push({ start: p.start, end: p.end, kind: 'parameter' });
      j++;
    }
    if (params.size === 0) continue;
    let end = tokens.length;
    let anonDepth = 0;
    for (let m = k + 1; m < tokens.length; m++) {
      const tk = tokens[m];
      if (tk.isLabelDef) {
        end = m;
        break;
      }
      if (tk.kind === 'anon') {
        anonDepth++;
        continue;
      }
      if (tk.kind === 'ret') {
        if (anonDepth > 0) {
          anonDepth--;
          continue;
        }
        let lineEnd = source.indexOf('\n', tk.start);
        if (lineEnd === -1) lineEnd = source.length;
        let q = m + 1;
        while (q < tokens.length && tokens[q].start < lineEnd) q++;
        end = q;
        break;
      }
    }
    shadows.push({ from: k + 1, to: end, params });
  }

  const ranges = paramDecls.slice();
  for (let idx = 0; idx < tokens.length; idx++) {
    const t = tokens[idx];
    const isBareV = t.kind === 'plain';
    const isBareAscii = t.kind === 'ascii' && IDENT.test(t.text);
    if (!isBareV && !isBareAscii) continue;
    let shadow = null;
    for (const s of shadows) {
      if (idx >= s.from && idx < s.to) {
        shadow = s.params;
        break;
      }
    }
    if (shadow && shadow.has(t.text)) {
      ranges.push({ start: t.start, end: t.end, kind: 'parameter' });
    } else if (labels.has(t.text)) {
      ranges.push({ start: t.start, end: t.end, kind: 'function' });
    }
  }
  return finish(ranges, starts);
}

function collectLabelTokens(source, data) {
  const starts = lineStartsOf(source);
  return isDense(source)
    ? collectDense(source, data, starts)
    : collectText(source, data, starts);
}

module.exports = { collectLabelTokens, isDense };
