// diff.cc — native N-API implementation of the makefun-diff 1.0.0 rule.
//
// The algorithm is the same rule solve.js implements in JavaScript: lines are
// cut after every '\n', interned to integer ids, the common prefix and suffix
// are trimmed, Myers's greedy search runs over the ids with a full trace and
// backtracks with the deletion-preferred tie-break, and the patch is built
// from the recovered runs. All work is on UTF-16 code units, so line equality
// is exactly the reference's (same code units, newline or its absence
// included), including lone surrogates.
//
// Build: g++ -O3 -fPIC -shared -DNAPI_VERSION=8 -I/usr/include/node diff.cc -o diff.node
// (N-API only, so the module loads on any Node with N-API support.)

#define NAPI_VERSION 8
#include <node_api.h>

#include <algorithm>
#include <cstdint>
#include <cstring>
#include <stdexcept>
#include <string>
#include <vector>

// ---------------------------------------------------------------- utilities

// Errors inside the diff are thrown and converted to a JS throw by the glue.

// ---------------------------------------------------------------- line table

// One line: a span of UTF-16 code units in one of the two input buffers.
struct Span {
  const char16_t* p;
  uint32_t len;
};

// Exact open-addressing table from line span to integer id. Equality is
// length plus memcmp, so equal ids mean equal lines, never a hash collision.
struct LineTable {
  std::vector<uint32_t> slot; // index+1 into ids, 0 = empty
  std::vector<Span> ids;      // id -> representative span
  uint32_t mask = 0;

  static uint64_t hashSpan(const char16_t* p, uint32_t len) {
    // FNV-1a over code units, then a splitmix-style final mix.
    uint64_t h = 0xcbf29ce484222325ull;
    for (uint32_t i = 0; i < len; i++) {
      h ^= p[i];
      h *= 0x100000001b3ull;
    }
    h ^= h >> 33;
    h *= 0xff51afd7ed558ccdull;
    h ^= h >> 33;
    return h;
  }

  explicit LineTable(uint32_t expected) {
    uint32_t cap = 64;
    while (cap < expected * 2) cap <<= 1;
    slot.assign(cap, 0);
    mask = cap - 1;
    ids.reserve(expected);
  }

  void grow() {
    std::vector<uint32_t> old = std::move(slot);
    uint32_t cap = (uint32_t)old.size() * 2;
    slot.assign(cap, 0);
    mask = cap - 1;
    for (uint32_t s : old) {
      if (!s) continue;
      const Span& sp = ids[s - 1];
      uint32_t i = (uint32_t)hashSpan(sp.p, sp.len) & mask;
      while (slot[i]) i = (i + 1) & mask;
      slot[i] = s;
    }
  }

  // The id of this line, interning it when unseen.
  uint32_t intern(const char16_t* p, uint32_t len) {
    if ((ids.size() + 1) * 2 > slot.size()) grow();
    uint32_t i = (uint32_t)hashSpan(p, len) & mask;
    for (;;) {
      uint32_t s = slot[i];
      if (!s) {
        uint32_t id = (uint32_t)ids.size();
        ids.push_back({p, len});
        slot[i] = id + 1;
        return id;
      }
      const Span& sp = ids[s - 1];
      if (sp.len == len && (len == 0 || std::memcmp(sp.p, p, (size_t)len * 2) == 0)) return s - 1;
      i = (i + 1) & mask;
    }
  }
};

// ---------------------------------------------------------------- the diff

struct Runs {
  // Packed runs: kind 0 keep, 1 delete, 2 insert; count per run.
  std::vector<uint8_t> kind;
  std::vector<int32_t> count;
  void push(uint8_t k, int32_t c) {
    if (!kind.empty() && kind.back() == k) count.back() += c;
    else { kind.push_back(k); count.push_back(c); }
  }
};

// Myers over integer ids, with the reference's exact tie-break (deletion
// when both candidates reach the same point), no edge pruning. Returns the
// runs of the middle slices a[0..n), b[0..m).
static Runs editRuns(const int32_t* a, int32_t n, const int32_t* b, int32_t m) {
  Runs out;
  if (n == 0 && m == 0) return out;
  // Trace: level d holds (x + 1) per diagonal, indexed by j = (k + d) / 2
  // (j = 0..d, k = 2j - d), -1 when the diagonal has no candidate. Level d
  // starts at offset d * (d + 1) / 2. A diagonal's two candidates at level
  // d - 1 are j - 1 (the deletion, from k - 1) and j (the insertion, from
  // k + 1), so the inner loop is plain array reads, no bounds checks.
  std::vector<int32_t> trace;
  trace.reserve(1 << 20);
  auto off = [](int32_t d) -> size_t { return (size_t)d * (d + 1) / 2; };
  auto at = [&](int32_t d, int32_t k) -> int32_t {
    int32_t j = (k + d) / 2;
    if (j < 0 || j > d) return -1;
    return trace[off(d) + (size_t)j];
  };
  auto snake = [&](int32_t x, int32_t k) {
    int32_t y = x - k;
    while (x + 1 < n && y + 1 < m && a[x + 1] == b[y + 1]) { ++x; ++y; }
    return x;
  };

  trace.assign(1, -1);
  trace[0] = snake(-1, 0) + 1;
  int32_t d = 0;
  int32_t kEnd = 0;
  bool done = (trace[0] >= n && trace[0] >= m);
  if (!done) {
    for (d = 1; d <= n + m; ++d) {
      if (d > 30000) throw std::runtime_error("makefun-diff-fast: edit distance too large for trace");
      size_t need = off(d) + (size_t)d + 1;
      if (trace.size() < need) trace.resize(need, -1);
      const int32_t* prev = trace.data() + off(d - 1);
      int32_t* cur = trace.data() + off(d);
      bool found = false;
      for (int32_t j = 0; j <= d; ++j) {
        int32_t k = 2 * j - d;
        int32_t rem = j >= 1 ? prev[j - 1] : -1; // (x + 1) on diagonal k - 1
        int32_t add = j <= d - 1 ? prev[j] : -1; // (x + 1) on diagonal k + 1
        bool canRemove = rem != -1 && rem < n;
        bool canAdd = add != -1 && add - 1 - k < m;
        if (!canRemove && !canAdd) { cur[j] = -1; continue; }
        // The candidate further into the old text, and the deletion when
        // both reach one point: byDeletion is rem (x + 1), byInsertion is
        // add - 1 (x).
        int32_t x = (canRemove && (!canAdd || rem >= add - 1)) ? rem : add - 1;
        int32_t xs = snake(x, k);
        cur[j] = xs + 1;
        if (xs + 1 >= n && xs - k + 1 >= m) { kEnd = k; found = true; break; }
      }
      if (found) break;
    }
    if (d > n + m) throw std::runtime_error("makefun-diff: the search ended without reaching both ends");
  }

  // Backtrack from (d, kEnd) with the same tie-break.
  std::vector<uint8_t> rk;
  std::vector<int32_t> rc;
  int32_t k = kEnd;
  int32_t x = at(d, k) - 1;
  for (; d > 0; --d) {
    int32_t rem = at(d - 1, k - 1);
    int32_t add = at(d - 1, k + 1);
    bool canRemove = rem != -1 && rem < n;
    bool canAdd = add != -1 && add - 1 - k < m;
    bool deletion = canRemove && (!canAdd || rem >= add - 1);
    int32_t xEdit = deletion ? rem : add - 1;
    if (x > xEdit) { rk.push_back(0); rc.push_back(x - xEdit); }
    rk.push_back(deletion ? 1 : 2);
    rc.push_back(1);
    if (deletion) { k -= 1; x = rem - 1; } else { k += 1; x = add - 1; }
  }
  if (x >= 0) { rk.push_back(0); rc.push_back(x + 1); }
  // Reverse and merge adjacent runs of one kind.
  for (size_t i = rk.size(); i-- > 0;) {
    if (!out.kind.empty() && out.kind.back() == rk[i]) out.count.back() += rc[i];
    else { out.kind.push_back(rk[i]); out.count.push_back(rc[i]); }
  }
  return out;
}

// A line as the patch writes it: op, the line, a newline, and "%" on a line
// of its own when the line had none.
static void written(std::u16string& out, char16_t op, const char16_t* p, uint32_t len) {
  out.push_back(op);
  out.append(reinterpret_cast<const char16_t*>(p), len);
  if (len == 0 || p[len - 1] != u'\n') {
    out.push_back(u'\n');
    out.push_back(u'%');
    out.push_back(u'\n');
  }
}

static std::u16string diffPatch(const char16_t* aBuf, size_t aLen,
                                const char16_t* bBuf, size_t bLen) {
  // Tokenize: cut after every '\n'; a last line with no '\n' is a line too.
  std::vector<Span> aLines, bLines;
  aLines.reserve(4096);
  bLines.reserve(4096);
  auto tokenize = [](const char16_t* buf, size_t len, std::vector<Span>& lines) {
    size_t start = 0;
    for (size_t i = 0; i < len; i++) {
      if (buf[i] == u'\n') {
        lines.push_back({buf + start, (uint32_t)(i + 1 - start)});
        start = i + 1;
      }
    }
    if (start < len) lines.push_back({buf + start, (uint32_t)(len - start)});
  };
  tokenize(aBuf, aLen, aLines);
  tokenize(bBuf, bLen, bLines);
  const int32_t n = (int32_t)aLines.size();
  const int32_t m = (int32_t)bLines.size();

  LineTable table((uint32_t)(aLines.size() + bLines.size()));
  std::vector<int32_t> aIds(n), bIds(m);
  for (int32_t i = 0; i < n; i++) aIds[i] = (int32_t)table.intern(aLines[i].p, aLines[i].len);
  for (int32_t i = 0; i < m; i++) bIds[i] = (int32_t)table.intern(bLines[i].p, bLines[i].len);

  // The common prefix, then the common suffix of what is left.
  int32_t prefix = 0;
  while (prefix < n && prefix < m && aIds[prefix] == bIds[prefix]) ++prefix;
  int32_t suffix = 0;
  while (suffix < n - prefix && suffix < m - prefix &&
         aIds[n - 1 - suffix] == bIds[m - 1 - suffix]) ++suffix;
  Runs runs;
  if (prefix > 0) runs.push(0, prefix);
  const int32_t n2 = n - prefix - suffix;
  const int32_t m2 = m - prefix - suffix;
  if (n2 > 0 || m2 > 0) {
    Runs mid = editRuns(aIds.data() + prefix, n2, bIds.data() + prefix, m2);
    for (size_t i = 0; i < mid.kind.size(); i++) runs.push(mid.kind[i], mid.count[i]);
  }
  if (suffix > 0) runs.push(0, suffix);

  // The change runs and the hunks, exactly as the reference builds them.
  struct Change { int32_t o, p, dels, ins; };
  std::vector<Change> changes;
  int32_t o = 0, p = 0, deleted = 0, inserted = 0;
  for (size_t i = 0; i < runs.kind.size(); i++) {
    int32_t cnt = runs.count[i];
    if (runs.kind[i] == 0) { o += cnt; p += cnt; continue; }
    Change* c = changes.empty() ? nullptr : &changes.back();
    if (!c || c->o + c->dels != o || c->p + c->ins != p) {
      changes.push_back({o, p, 0, 0});
      c = &changes.back();
    }
    if (runs.kind[i] == 1) { c->dels += cnt; o += cnt; deleted += cnt; }
    else { c->ins += cnt; p += cnt; inserted += cnt; }
  }
  std::vector<std::vector<Change>> hunks;
  for (const Change& c : changes) {
    if (!hunks.empty()) {
      const Change& prev = hunks.back().back();
      if (c.o - (prev.o + prev.dels) <= 2 * 3) { hunks.back().push_back(c); continue; }
    }
    hunks.push_back({c});
  }

  std::u16string out;
  out.reserve((size_t)(aLen + bLen) / 4 + 1024);
  auto appendNum = [&](int32_t v) {
    if (v == 0) { out.push_back(u'0'); return; }
    char tmp[16];
    int t = 0;
    while (v > 0) { tmp[t++] = (char)('0' + v % 10); v /= 10; }
    while (t > 0) out.push_back((char16_t)tmp[--t]);
  };
  out.append(u"makefun-diff/1 old=");
  appendNum(n);
  out.append(u" new=");
  appendNum(m);
  out.append(u" hunks=");
  appendNum((int32_t)hunks.size());
  out.append(u" deleted=");
  appendNum(deleted);
  out.append(u" inserted=");
  appendNum(inserted);
  out.push_back(u'\n');
  for (const auto& h : hunks) {
    const Change& first = h.front();
    const Change& last = h.back();
    int32_t oldStart = first.o - 3 > 0 ? first.o - 3 : 0;
    int32_t newStart = first.p - (first.o - oldStart);
    int32_t after = n - (last.o + last.dels);
    if (after > 3) after = 3;
    int32_t oldEnd = last.o + last.dels + after;
    int32_t newEnd = last.p + last.ins + after;
    out.push_back(u'@');
    out.push_back(u' ');
    appendNum(oldStart + 1);
    out.push_back(u' ');
    appendNum(oldEnd - oldStart);
    out.push_back(u' ');
    appendNum(newStart + 1);
    out.push_back(u' ');
    appendNum(newEnd - newStart);
    out.push_back(u'\n');
    int32_t at = oldStart;
    for (const Change& c : h) {
      for (; at < c.o; ++at) written(out, u'=', aLines[at].p, aLines[at].len);
      for (int32_t i = 0; i < c.dels; i++) written(out, u'-', aLines[c.o + i].p, aLines[c.o + i].len);
      for (int32_t i = 0; i < c.ins; i++) written(out, u'+', bLines[c.p + i].p, bLines[c.p + i].len);
      at = c.o + c.dels;
    }
    for (; at < oldEnd; ++at) written(out, u'=', aLines[at].p, aLines[at].len);
  }
  return out;
}

// ---------------------------------------------------------------- N-API glue

static napi_value Diff(napi_env env, napi_callback_info info) {
  size_t argc = 2;
  napi_value argv[2];
  if (napi_get_cb_info(env, info, &argc, argv, nullptr, nullptr) != napi_ok || argc < 2) {
    napi_throw_type_error(env, nullptr, "diff(old, new): two strings");
    return nullptr;
  }
  napi_valuetype t0, t1;
  napi_typeof(env, argv[0], &t0);
  napi_typeof(env, argv[1], &t1);
  if (t0 != napi_string || t1 != napi_string) {
    napi_throw_type_error(env, nullptr, "makefun-diff: the input is { old, new }, two strings");
    return nullptr;
  }
  size_t aLen = 0, bLen = 0;
  napi_get_value_string_utf16(env, argv[0], nullptr, 0, &aLen);
  napi_get_value_string_utf16(env, argv[1], nullptr, 0, &bLen);
  std::vector<char16_t> aBuf(aLen + 1), bBuf(bLen + 1);
  napi_get_value_string_utf16(env, argv[0], aBuf.data(), aLen + 1, &aLen);
  napi_get_value_string_utf16(env, argv[1], bBuf.data(), bLen + 1, &bLen);
  std::u16string patch;
  try {
    patch = diffPatch(aBuf.data(), aLen, bBuf.data(), bLen);
  } catch (const std::exception& e) {
    napi_throw_error(env, nullptr, e.what());
    return nullptr;
  }
  napi_value result;
  if (napi_create_string_utf16(env, reinterpret_cast<const char16_t*>(patch.data()),
                               patch.size(), &result) != napi_ok) return nullptr;
  return result;
}

static napi_value Init(napi_env env, napi_value exports) {
  napi_property_descriptor desc = {"diff", nullptr, Diff, nullptr, nullptr, nullptr, napi_default, nullptr};
  napi_define_properties(env, exports, 1, &desc);
  return exports;
}

NAPI_MODULE(NODE_GYP_MODULE_NAME, Init)
