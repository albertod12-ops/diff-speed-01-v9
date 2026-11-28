// diff-speed v9: the v7 solver (anchor split + V-array Myers, GAP 750)
// ported to a native N-API addon (solve.cc, built from the same
// algorithm), driven from here. The addon does the whole job
// (tokenize + intern + anchors + search + patch + the answers.json
// bytes); this file only moves bytes in and out of it. The file path
// is fastest: runAllFile lets the addon mmap the input and write the
// output itself, so no bytes cross the JS boundary at all.
//
// If the addon cannot load (wrong Node ABI, wrong libc, missing
// file), the fallback below answers instead: the same reference
// search and builder, written fresh in JS, without the anchor split
// (slower, still the reference's answer). The fallback is a safety
// net only; the graded run uses the native path.

import { readFileSync, writeFileSync } from 'node:fs';
import { createRequire } from 'node:module';

const require = createRequire(import.meta.url);
let native = null;
try {
  native = require('./solve.node');
} catch (e) {
  native = null;
}

const utf8Encode = new TextEncoder();
const utf8Decode = new TextDecoder();

function nativeRunCase(oldText, newText, raw) {
  const oldBuf = utf8Encode.encode(oldText);
  const newBuf = utf8Encode.encode(newText);
  return utf8Decode.decode(native.runCase(oldBuf, newBuf, raw ? 1 : 0));
}

/** One case's texts as JSON-escaped spans (as they sit in cases.json). */
export function runRaw(oldSpan, newSpan) {
  if (native) return nativeRunCase(oldSpan, newSpan, true);
  return jsSolve(tokenizeRaw(oldSpan), tokenizeRaw(newSpan), true);
}

/** One case's plain texts. */
export function run(input) {
  if (native) return nativeRunCase(input.old, input.new, false);
  return jsSolve(tokenize(input.old), tokenize(input.new), false);
}

/** The whole cases.json file (a Buffer): the answers.json bytes. */
export function runAll(casesBuf) {
  if (native) return native.runAll(casesBuf).toString('utf8');
  const spans = extractSpans(casesBuf.toString('utf8'));
  let answers;
  if (spans !== null) {
    answers = spans.map(([o, n]) => runRaw(o, n));
  } else {
    answers = JSON.parse(casesBuf.toString('utf8')).map((c) => run(c.input));
  }
  return JSON.stringify(answers);
}

/**
 * Fastest path: the addon mmaps the input file, solves, and writes
 * the answers file itself. Returns the answers length, or -1 when the
 * native call failed (the JS path below then answers instead).
 */
export function runAllFile(inPath, outPath) {
  if (native) {
    const r = native.runAllFile(inPath, outPath);
    if (r >= 0) return r;
  }
  writeFileSync(outPath, runAll(readFileSync(inPath)));
  return -1;
}

// ---- the JS fallback: the reference search and builder, no anchors ----
// Written fresh from the rule in the kit's RULES.txt. The search is the
// reference's greedy Myers (furthest into the old text wins, deletion
// wins ties); the builder is the reference's builder. No cut points:
// the whole middle is searched as one piece, exactly like the reference.

const KEEP = 0;
const DEL = 1;
const INS = 2;

function tokenize(text) {
  const parts = text.split('\n');
  const last = parts.length - 1;
  if (parts[last] === '') parts.length = last;
  return { parts, bare: text !== '' && text[text.length - 1] !== '\n', raw: false };
}

function tokenizeRaw(span) {
  const parts = span.split('\\n');
  const last = parts.length - 1;
  if (parts[last] === '') parts.length = last;
  const n = span.length;
  const bare = span !== '' && !(n >= 2 && span.charCodeAt(n - 2) === 92 && span.charCodeAt(n - 1) === 110);
  return { parts, bare, raw: true };
}

function intern(aTok, bTok) {
  const ids = new Map();
  const a = new Int32Array(aTok.parts.length);
  const b = new Int32Array(bTok.parts.length);
  let next = 0;
  for (let i = 0; i < aTok.parts.length; i++) {
    const s = aTok.parts[i];
    let id = ids.get(s);
    if (id === undefined) { id = next++; ids.set(s, id); }
    a[i] = id * 2 + (aTok.bare && i === aTok.parts.length - 1 ? 1 : 0);
  }
  for (let i = 0; i < bTok.parts.length; i++) {
    const s = bTok.parts[i];
    let id = ids.get(s);
    if (id === undefined) { id = next++; ids.set(s, id); }
    b[i] = id * 2 + (bTok.bare && i === bTok.parts.length - 1 ? 1 : 0);
  }
  return { a, b };
}

function myersRuns(A, B, a0, a1, b0, b1) {
  const n = a1 - a0;
  const m = b1 - b0;
  if (n === 0) return m === 0 ? [] : [INS, m];
  if (m === 0) return [DEL, n];
  let x = 0;
  let y = 0;
  while (x < n && y < m && A[a0 + x] === B[b0 + y]) { x++; y++; }
  // V rows: row d starts at d*d; each row holds 2d+1 diagonals.
  let flat = new Int32Array(4096);
  let flatCap = 4096;
  const ensure = (d) => {
    if (d * d + 2 * d < flatCap) return;
    let nc = flatCap;
    while (d * d + 2 * d >= nc) nc *= 4;
    const nf = new Int32Array(nc);
    nf.set(flat);
    flat = nf;
    flatCap = nc;
  };
  flat[0] = x;
  if (x === n && y === m) return [KEEP, x];
  let D = -1;
  let endK = 0;
  let found = false;
  for (let d = 1; d <= n + m && !found; d++) {
    ensure(d);
    const base = d * d;
    const prevBase = (d - 1) * (d - 1);
    const plen = 2 * (d - 1) + 1;
    let di = -2;
    let ii = 0;
    let wi = 0;
    for (let k = -d; k <= d; k += 2, di += 2, ii += 2, wi += 2) {
      const xd = di >= 0 && di < plen ? flat[prevBase + di] : -1;
      const delOk = xd >= 0 && xd < n;
      const delX = xd + 1;
      const xi = ii >= 0 && ii < plen ? flat[prevBase + ii] : -1;
      const insOk = xi >= 0 && xi - k <= m;
      if (!delOk && !insOk) continue;
      const takeDel = delOk && (!insOk || delX >= xi);
      let xx = takeDel ? delX : xi;
      let yy = xx - k;
      while (xx < n && yy < m && A[a0 + xx] === B[b0 + yy]) { xx++; yy++; }
      flat[base + wi] = xx;
      if (xx === n && yy === m) { D = d; endK = k; found = true; break; }
    }
  }
  const rev = [];
  let d = D;
  let k = endK;
  let cx = flat[D * D + endK + D];
  while (d > 0) {
    const prevBase = (d - 1) * (d - 1);
    const plen = 2 * (d - 1) + 1;
    const di = (k - 1) + (d - 1);
    const xd = di >= 0 && di < plen ? flat[prevBase + di] : -1;
    const delOk = xd >= 0 && xd < n;
    const delX = xd + 1;
    const ii = (k + 1) + (d - 1);
    const xi = ii >= 0 && ii < plen ? flat[prevBase + ii] : -1;
    const insOk = xi >= 0 && xi - k <= m;
    const takeDel = delOk && (!insOk || delX >= xi);
    const xPre = takeDel ? delX : xi;
    const snake = cx - xPre;
    if (snake > 0) rev.push(KEEP, snake);
    rev.push(takeDel ? DEL : INS, 1);
    if (takeDel) { cx = xd; k = k - 1; } else { cx = xi; k = k + 1; }
    d--;
  }
  if (cx > 0) rev.push(KEEP, cx);
  const runs = [];
  for (let i = rev.length - 2; i >= 0; i -= 2) {
    const kind = rev[i];
    const c = rev[i + 1];
    if (runs.length && runs[runs.length - 2] === kind) runs[runs.length - 1] += c;
    else runs.push(kind, c);
  }
  return runs;
}

function emitLines(parts, op, lines, start, count, isBare, raw) {
  if (count === 0) return;
  for (let j = 0; j < count; j++) {
    const line = lines[start + j];
    parts.push(op);
    if (raw) {
      const L = line.length;
      if (L >= 2 && line.charCodeAt(L - 2) === 92 && line.charCodeAt(L - 1) === 114) {
        parts.push(line.slice(0, L - 2));
        parts.push('\r\n');
        continue;
      }
    }
    parts.push(line);
    parts.push('\n');
  }
  if (isBare) parts.push('%\n');
}

function buildPatch(aTok, bTok, runs) {
  const aLines = aTok.parts;
  const bLines = bTok.parts;
  const n = aLines.length;
  const m = bLines.length;
  const co = [];
  const cp = [];
  const cd = [];
  const ci = [];
  let o = 0;
  let p = 0;
  let deleted = 0;
  let inserted = 0;
  for (let i = 0; i < runs.length; i += 2) {
    const kind = runs[i];
    const c = runs[i + 1];
    if (kind === KEEP) { o += c; p += c; continue; }
    const last = co.length - 1;
    if (last >= 0 && co[last] + cd[last] === o && cp[last] + ci[last] === p) {
      if (kind === DEL) { cd[last] += c; o += c; deleted += c; }
      else { ci[last] += c; p += c; inserted += c; }
    } else {
      co.push(o);
      cp.push(p);
      cd.push(kind === DEL ? c : 0);
      ci.push(kind === DEL ? 0 : c);
      if (kind === DEL) { o += c; deleted += c; }
      else { p += c; inserted += c; }
    }
  }
  const parts = [];
  let hunks = 0;
  let h = 0;
  const nCh = co.length;
  while (h < nCh) {
    let hEnd = h;
    while (hEnd + 1 < nCh && co[hEnd + 1] - (co[hEnd] + cd[hEnd]) <= 6) hEnd++;
    hunks++;
    const oldStart = Math.max(0, co[h] - 3);
    const newStart = cp[h] - (co[h] - oldStart);
    const after = Math.min(3, n - (co[hEnd] + cd[hEnd]));
    const oldEnd = co[hEnd] + cd[hEnd] + after;
    const newEnd = cp[hEnd] + ci[hEnd] + after;
    parts.push(`@ ${oldStart + 1} ${oldEnd - oldStart} ${newStart + 1} ${newEnd - newStart}\n`);
    let at = oldStart;
    for (let k = h; k <= hEnd; k++) {
      emitLines(parts, '=', aLines, at, co[k] - at, false, aTok.raw);
      emitLines(parts, '-', aLines, co[k], cd[k], aTok.bare && co[k] + cd[k] === n, aTok.raw);
      emitLines(parts, '+', bLines, cp[k], ci[k], bTok.bare && cp[k] + ci[k] === m, bTok.raw);
      at = co[k] + cd[k];
    }
    emitLines(parts, '=', aLines, at, oldEnd - at, aTok.bare && oldEnd === n, aTok.raw);
    h = hEnd + 1;
  }
  return `makefun-diff/1 old=${n} new=${m} hunks=${hunks} deleted=${deleted} inserted=${inserted}\n` + parts.join('');
}

function jsSolve(aTok, bTok, raw) {
  const { a, b } = intern(aTok, bTok);
  const n = a.length;
  const m = b.length;
  let p = 0;
  while (p < n && p < m && a[p] === b[p]) p++;
  let s = 0;
  while (s < n - p && s < m - p && a[n - 1 - s] === b[m - 1 - s]) s++;
  const runs = [];
  if (p > 0) runs.push(KEEP, p);
  if (p < n - s || p < m - s) {
    const sub = myersRuns(a, b, p, n - s, p, m - s);
    for (let i = 0; i < sub.length; i += 2) {
      if (runs.length && runs[runs.length - 2] === sub[i]) runs[runs.length - 1] += sub[i + 1];
      else runs.push(sub[i], sub[i + 1]);
    }
  }
  if (s > 0) {
    if (runs.length && runs[runs.length - 2] === KEEP) runs[runs.length - 1] += s;
    else runs.push(KEEP, s);
  }
  return buildPatch(aTok, bTok, runs);
}

function findStringEnd(t, open) {
  let i = t.indexOf('"', open + 1);
  while (i !== -1) {
    let bs = 0;
    let j = i - 1;
    while (j > open && t.charCodeAt(j) === 92) { bs++; j--; }
    if (bs % 2 === 0) return i;
    i = t.indexOf('"', i + 1);
  }
  return -1;
}

function extractSpans(t) {
  const spans = [];
  let pos = 0;
  for (;;) {
    const oi = t.indexOf('"old"', pos);
    if (oi === -1) break;
    const colon = t.indexOf(':', oi + 5);
    if (colon === -1) return null;
    const openOld = t.indexOf('"', colon + 1);
    if (openOld === -1) return null;
    const closeOld = findStringEnd(t, openOld);
    if (closeOld === -1) return null;
    const ni = t.indexOf('"new"', closeOld + 1);
    if (ni === -1) return null;
    const colon2 = t.indexOf(':', ni + 5);
    if (colon2 === -1) return null;
    const openNew = t.indexOf('"', colon2 + 1);
    if (openNew === -1) return null;
    const closeNew = findStringEnd(t, openNew);
    if (closeNew === -1) return null;
    spans.push([t.slice(openOld + 1, closeOld), t.slice(openNew + 1, closeNew)]);
    pos = closeNew + 1;
  }
  return spans.length === 0 ? null : spans;
}
