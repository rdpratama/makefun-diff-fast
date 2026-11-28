// makefun-diff-fast: a faster drop-in for makefun-diff 1.0.0.
//
// The answer is make.fun's own patch of { old, new }: the texts are cut into
// lines after every "\n", the common prefix of lines is kept, then the common
// suffix of what is left, and between them Myers's greedy search runs from the
// first lines, keeping on each diagonal the path reaching furthest into the old
// text and, when a deletion and an insertion reach the same point, the
// deletion's; it never moves past either text's end, prunes no edge diagonal,
// and follows every run of lines equal in both as far as it goes. The first
// path to reach both ends is the script. The patch then lists each change run
// with up to 3 kept lines before and after it, merging runs at most 6 kept
// lines apart into one hunk.
//
// This module implements that rule directly over integer line ids: lines are
// interned once per case, the Myers search keeps a full trace of furthest
// x-positions per diagonal and backtracks with the same tie-break, and the
// patch is built from the recovered runs. A native addon (diff.node, built
// from diff.cc) runs the same algorithm in C++; this JavaScript is the
// fallback when the addon cannot load.

import { createRequire } from 'node:module';

// The native addon, loaded when present; the JavaScript below runs when it
// cannot load (another architecture, a container without dlopen).
let nativeDiff = null;
try {
  const mod = createRequire(import.meta.url)('./diff.node');
  if (mod !== null && typeof mod === 'object' && typeof mod.diff === 'function') nativeDiff = mod.diff;
} catch {
  nativeDiff = null;
}

const KEEP = 0;
const DELETE = 1;
const INSERT = 2;

/** A text's lines, each with its "\n" (the last one without, when the text does not end in one). */
function tokenize(text) {
  const parts = text.split('\n');
  const lines = new Array(parts.length);
  const last = parts.length - 1;
  let n = 0;
  for (let i = 0; i < last; i++) lines[n++] = parts[i] + '\n';
  if (parts[last] !== '') lines[n++] = parts[last];
  lines.length = n;
  return lines;
}

/** The runs of the edit script of oldIds into newIds: [{ kind, count }], in order. */
function editRuns(a, b) {
  const n = a.length;
  const m = b.length;
  // trace[d] is an Int32Array over k = -d..d holding (x + 1) of the furthest
  // point reached on that diagonal after d edits and its snake, or -1 when the
  // diagonal has no candidate (x + 1 is 0..n, so -1 is free as the sentinel).
  const trace = [];
  const width = (d) => 2 * d + 1;
  const at = (d, k) => { const i = k + d; return i < 0 || i >= trace[d].length ? -1 : trace[d][i]; };
  const set = (d, k, v) => { trace[d][k + d] = v; };

  const snake = (x, k) => {
    let y = x - k;
    while (x + 1 < n && y + 1 < m && a[x + 1] === b[y + 1]) { x++; y++; }
    return x;
  };

  let d = 0;
  let kEnd = 0;
  trace[0] = new Int32Array(1).fill(-1);
  set(0, 0, snake(-1, 0) + 1);
  if (at(0, 0) - 1 + 1 >= n && at(0, 0) - 1 - 0 + 1 >= m) {
    return at(0, 0) > 0 ? [{ kind: KEEP, count: at(0, 0) }] : [];
  }
  outer: for (d = 1; d <= n + m; d++) {
    trace[d] = new Int32Array(width(d)).fill(-1);
    for (let k = -d; k <= d; k += 2) {
      const rem = at(d - 1, k - 1); // (x + 1) on diagonal k - 1, -1 if none
      const add = at(d - 1, k + 1); // (x + 1) on diagonal k + 1, -1 if none
      const canRemove = rem !== -1 && rem < n; // rem is x + 1; need x + 1 < n
      const canAdd = add !== -1 && add - 1 - k < m; // new y is x - k; need it < m
      if (!canRemove && !canAdd) continue;
      // The candidate further into the old text, and the deletion when both
      // reach one point: byDeletion is rem (x + 1), byInsertion is add - 1 (x).
      const x = canRemove && (!canAdd || rem >= add - 1) ? rem : add - 1;
      const xs = snake(x, k);
      set(d, k, xs + 1);
      if (xs + 1 >= n && xs - k + 1 >= m) { kEnd = k; break outer; }
    }
  }

  // Backtrack from (d, kEnd) with the same tie-break, rebuilding the runs.
  const rev = [];
  let k = kEnd;
  let x = at(d, k) - 1;
  for (; d > 0; d--) {
    const rem = at(d - 1, k - 1);
    const add = at(d - 1, k + 1);
    const canRemove = rem !== -1 && rem < n;
    const canAdd = add !== -1 && add - 1 - k < m;
    const deletion = canRemove && (!canAdd || rem >= add - 1);
    const xEdit = deletion ? rem : add - 1;
    if (x > xEdit) rev.push({ kind: KEEP, count: x - xEdit });
    rev.push({ kind: deletion ? DELETE : INSERT, count: 1 });
    if (deletion) { k = k - 1; x = rem - 1; }
    else { k = k + 1; x = add - 1; }
  }
  if (x >= 0) rev.push({ kind: KEEP, count: x + 1 });
  rev.reverse();
  // Merge adjacent runs of one kind (the backtrack emits one edit at a time).
  const runs = [];
  for (const r of rev) {
    const last = runs[runs.length - 1];
    if (last !== undefined && last.kind === r.kind) last.count += r.count;
    else runs.push({ kind: r.kind, count: r.count });
  }
  return runs;
}

/** A line as the patch writes it: its op, the line, a newline, and "%" on a line of its own when it had none. */
function written(op, line) {
  return line.endsWith('\n') ? op + line : op + line + '\n%\n';
}

/** makefun-diff 1.0.0's answer for one case's input, computed by the rule above. */
function runJs(input) {
  if (input === null || typeof input !== 'object' || typeof input.old !== 'string' || typeof input.new !== 'string') {
    throw new TypeError('makefun-diff: the input is { old, new }, two strings');
  }
  const a = tokenize(input.old);
  const b = tokenize(input.new);
  const n = a.length;
  const m = b.length;

  // Intern the lines to ids (one id per distinct line, shared by both texts).
  const ids = new Map();
  const aIds = new Int32Array(n);
  const bIds = new Int32Array(m);
  let nextId = 0;
  for (let i = 0; i < n; i++) {
    let id = ids.get(a[i]);
    if (id === undefined) { id = nextId++; ids.set(a[i], id); }
    aIds[i] = id;
  }
  for (let i = 0; i < m; i++) {
    let id = ids.get(b[i]);
    if (id === undefined) { id = nextId++; ids.set(b[i], id); }
    bIds[i] = id;
  }

  // The common prefix, then the common suffix of what is left.
  let prefix = 0;
  while (prefix < n && prefix < m && aIds[prefix] === bIds[prefix]) prefix++;
  let suffix = 0;
  while (suffix < n - prefix && suffix < m - prefix && aIds[n - 1 - suffix] === bIds[m - 1 - suffix]) suffix++;
  const runs = [];
  if (prefix > 0) runs.push({ kind: KEEP, count: prefix });
  runs.push(...editRuns(aIds.subarray(prefix, n - suffix), bIds.subarray(prefix, m - suffix)));
  if (suffix > 0) runs.push({ kind: KEEP, count: suffix });

  // The change runs: each a stretch of deletions and insertions between two kept lines, at old line o and new line p.
  const changes = [];
  let o = 0;
  let p = 0;
  let deleted = 0;
  let inserted = 0;
  for (const r of runs) {
    if (r.kind === KEEP) { o += r.count; p += r.count; continue; }
    let c = changes[changes.length - 1];
    if (c === undefined || c.o + c.dels !== o || c.p + c.ins !== p) {
      c = { o, p, dels: 0, ins: 0 };
      changes.push(c);
    }
    if (r.kind === DELETE) { c.dels += r.count; o += r.count; deleted += r.count; }
    else { c.ins += r.count; p += r.count; inserted += r.count; }
  }

  // The hunks: change runs at most 2 * 3 kept lines apart share one.
  const hunks = [];
  for (const c of changes) {
    const h = hunks[hunks.length - 1];
    const prev = h !== undefined ? h[h.length - 1] : undefined;
    if (prev !== undefined && c.o - (prev.o + prev.dels) <= 2 * 3) h.push(c);
    else hunks.push([c]);
  }
  const out = [`makefun-diff/1 old=${n} new=${m} hunks=${hunks.length} deleted=${deleted} inserted=${inserted}\n`];
  for (const h of hunks) {
    const first = h[0];
    const last = h[h.length - 1];
    const oldStart = Math.max(0, first.o - 3);
    const newStart = first.p - (first.o - oldStart);
    const after = Math.min(3, n - (last.o + last.dels));
    const oldEnd = last.o + last.dels + after;
    const newEnd = last.p + last.ins + after;
    out.push(`@ ${oldStart + 1} ${oldEnd - oldStart} ${newStart + 1} ${newEnd - newStart}\n`);
    let at = oldStart;
    for (const c of h) {
      for (; at < c.o; at++) out.push(written('=', a[at]));
      for (let i = 0; i < c.dels; i++) out.push(written('-', a[c.o + i]));
      for (let i = 0; i < c.ins; i++) out.push(written('+', b[c.p + i]));
      at = c.o + c.dels;
    }
    for (; at < oldEnd; at++) out.push(written('=', a[at]));
  }
  return out.join('');
}

export function run(input) {
  if (input === null || typeof input !== 'object' || typeof input.old !== 'string' || typeof input.new !== 'string') {
    throw new TypeError('makefun-diff: the input is { old, new }, two strings');
  }
  if (nativeDiff !== null) {
    try {
      return nativeDiff(input.old, input.new);
    } catch {
      // A native failure falls through to the JavaScript implementation.
    }
  }
  return runJs(input);
}
