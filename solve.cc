// diff-speed v9: native N-API port of the v7 solver (which is the v5
// algorithm: anchor split GAP 750 + V-array Myers + reference patch
// builder, ported to WASM in v6/v7). This is a faithful port: same cut
// rule, same search rule (furthest into the old text wins, deletion
// wins ties, no edge pruning), same patch builder, so its answers are
// the reference's answers. All work is on raw bytes; there is no
// JSON.parse anywhere on the hot path. The native entry points take a
// Buffer (runAll/runCase) or file paths (runAllFile: mmap in, write
// out, no copies across the JS boundary at all).
//
// Why native: the WASM build pays a cold first-run cost (Liftoff, no
// tier-up on a single shot, ~119-141 ms) that the final heat measures
// in a fresh process every round. Native code has no tier-up: the
// first call runs at full speed. The JS driver is kept as thin as
// possible (solve.js only moves bytes; main.ts only names the paths).
//
// N-API version 8 is used on purpose: it exists in every Node >= 14,
// so the prebuilt .node loads on the grader's pinned Node 22.23.4
// exactly as it loads here. The addon is built with -static-libstdc++
// -static-libgcc so it carries its own C++ runtime (the grader image
// is Debian bookworm, older than this build host), and with the plain
// x86-64 baseline (no -march=native: the grader CPU is not this CPU).

#define NAPI_VERSION 8
#include <node_api.h>

#include <cstdint>
#include <cstdlib>
#include <cstring>
#include <fcntl.h>
#include <sys/mman.h>
#include <sys/stat.h>
#include <unistd.h>

namespace {

const int32_t GAP = 750;
const int32_t KEEP = 0;
const int32_t DEL = 1;
const int32_t INS = 2;

// ---- fixed arena (bump, reset per call) ----
// One malloc'd block, never moved, never grown past its cap: pointers
// into it stay valid for the whole call. The practice set needs ~18MB
// of working heap; 128MB leaves wide headroom inside the 1024MB
// container. The flat V store lives outside it (it grows like the JS
// version's Int32Array).
const size_t ARENA_CAP = 128u << 20;
static char* arenaBase = nullptr;
static size_t arenaOff = 0;
static void arenaInit() {
  if (!arenaBase) arenaBase = (char*)std::malloc(ARENA_CAP);
}
static void* arenaAlloc(size_t n) {
  n = (n + 7) & ~size_t(7);
  if (arenaOff + n > ARENA_CAP) std::abort();  // never for this competition's case sizes
  void* p = arenaBase + arenaOff;
  arenaOff += n;
  return p;
}

// ---- output byte buffer (grows; only the final pointer is read) ----
struct ByteBuf {
  char* p = nullptr;
  size_t len = 0;
  size_t cap = 0;
  void ensure(size_t n) {
    if (len + n <= cap) return;
    size_t nc = cap ? cap : 65536;
    while (len + n > nc) nc *= 2;
    p = (char*)std::realloc(p, nc);
    cap = nc;
  }
  void byte(uint8_t b) { ensure(1); p[len++] = (char)b; }
  void bytes(const void* s, size_t n) {
    if (n == 0) return;
    ensure(n);
    std::memcpy(p + len, s, n);
    len += n;
  }
  void str(const char* s) { bytes(s, std::strlen(s)); }
  void u32(uint32_t v) {
    if (v == 0) { byte('0'); return; }
    char tmp[12];
    int n = 0;
    while (v > 0) { tmp[n++] = (char)('0' + (v % 10)); v /= 10; }
    ensure((size_t)n);
    for (int i = n - 1; i >= 0; i--) p[len++] = tmp[i];
  }
  void reset() { len = 0; }
};
static ByteBuf outBuf;  // one case's patch
static ByteBuf ansBuf;  // the whole answers.json

// ---- byte helpers ----
static inline bool eqBytes(const uint8_t* a, const uint8_t* b, size_t n) {
  return std::memcmp(a, b, n) == 0;
}

// ---- cheap line key: first 8 + last 8 bytes + length, two multiplies ----
// Same distributor as v6/v7: identity is always decided by eqBytes, so
// any deterministic distributor works. Forced nonzero: 0 means an
// empty slot.
static const uint64_t KEY_MUL_A = 0x9E3779B97F4A7C15ULL;
static const uint64_t KEY_MUL_B = 0xBF58476D1CE4E5B9ULL;
static inline uint64_t lineKey(const uint8_t* p, uint32_t len, int bare) {
  uint64_t a, b = 0;
  if (len >= 8) {
    std::memcpy(&a, p, 8);
    std::memcpy(&b, p + len - 8, 8);
  } else {
    a = 0;
    for (uint32_t j = 0; j < len; j++) a |= (uint64_t)p[j] << (j * 8);
  }
  uint64_t k = (a * KEY_MUL_A) ^ (b * KEY_MUL_B) ^ ((uint64_t)(len + 1) * 0x100000001B3ULL) ^ ((uint64_t)bare << 56);
  return k == 0 ? 1 : k;
}

// ---- intern table: (bytes, bare) -> base id ----
// Slot: key u64, ptr, len u32, baseId int32. 32768 slots, same as v7.
// Only occupied slots are cleared per case (used-list), not the table.
static const int32_t TAB_SLOTS = 32768;
static const int32_t TAB_MASK = TAB_SLOTS - 1;
struct TabSlot {
  uint64_t key = 0;
  const uint8_t* ptr = nullptr;
  uint32_t len = 0;
  int32_t id = 0;
};
static TabSlot tab[TAB_SLOTS];
static int32_t tabNext = 0;
static int32_t tabUsed[TAB_SLOTS];
static int32_t tabUsedLen = 0;

static void tabClear() {
  for (int32_t i = 0; i < tabUsedLen; i++) tab[tabUsed[i]].key = 0;
  tabUsedLen = 0;
  tabNext = 0;
}

static int32_t intern(const uint8_t* p, uint32_t len, int bare) {
  const uint64_t k = lineKey(p, len, bare);
  int32_t s = (int32_t)(k & (uint64_t)TAB_MASK);
  for (;;) {
    TabSlot& slot = tab[s];
    if (slot.key == 0) {
      slot.key = k;
      slot.ptr = p;
      slot.len = len;
      slot.id = tabNext;
      tabUsed[tabUsedLen++] = s;
      tabNext++;
      return tabNext - 1;
    }
    if (slot.key == k && slot.len == len && eqBytes(slot.ptr, p, len)) return slot.id;
    s = (s + 1) & TAB_MASK;
  }
}

// ---- SWAR byte search: first position >= from holding byte b, or -1 ----
static const uint64_t ONES = 0x0101010101010101ULL;
static const uint64_t HIBITS = 0x8080808080808080ULL;
static int32_t findByte(const uint8_t* buf, int32_t from, int32_t end, uint8_t b) {
  const uint64_t pat = (uint64_t)b * 0x0101010101010101ULL;
  int32_t i = from;
  const int32_t end8 = end - 7;
  while (i <= end8) {
    uint64_t w;
    std::memcpy(&w, buf + i, 8);
    const uint64_t x = w ^ pat;
    const uint64_t hz = (x - ONES) & ~x & HIBITS;
    if (hz != 0) return i + (int32_t)(__builtin_ctzll(hz) >> 3);
    i += 8;
  }
  while (i < end) {
    if (buf[i] == b) return i;
    i++;
  }
  return -1;
}

// The closing quote of the string whose opening quote is at `open`, or
// -1. A quote preceded by an odd run of backslashes is escaped.
static int32_t findStringEnd(const uint8_t* buf, int32_t end, int32_t open) {
  int32_t i = findByte(buf, open + 1, end, 0x22);
  while (i != -1) {
    int32_t bs = 0;
    int32_t j = i - 1;
    while (j > open && buf[j] == 0x5c) { bs++; j--; }
    if (bs % 2 == 0) return i;
    i = findByte(buf, i + 1, end, 0x22);
  }
  return -1;
}

// Find one case's old/new spans in the cases.json bytes, starting the
// search at `pos`. Writes [oldPtr, oldLen, newPtr, newLen] (offsets into
// buf) into `out` and returns the position just past the new string,
// or -1 when no more cases.
static int32_t extractOne(const uint8_t* buf, int32_t end, int32_t pos, int32_t* out) {
  int32_t oi = -1;
  int32_t q = findByte(buf, pos, end, 0x22);
  while (q != -1) {
    if (q + 4 < end && buf[q + 1] == 0x6f && buf[q + 2] == 0x6c && buf[q + 3] == 0x64 && buf[q + 4] == 0x22) { oi = q; break; }
    q = findByte(buf, q + 1, end, 0x22);
  }
  if (oi == -1) return -1;
  const int32_t colon = findByte(buf, oi + 5, end, 0x3a);
  if (colon == -1) return -1;
  const int32_t openOld = findByte(buf, colon + 1, end, 0x22);
  if (openOld == -1) return -1;
  const int32_t closeOld = findStringEnd(buf, end, openOld);
  if (closeOld == -1) return -1;
  int32_t ni = -1;
  q = findByte(buf, closeOld + 1, end, 0x22);
  while (q != -1) {
    if (q + 4 < end && buf[q + 1] == 0x6e && buf[q + 2] == 0x65 && buf[q + 3] == 0x77 && buf[q + 4] == 0x22) { ni = q; break; }
    q = findByte(buf, q + 1, end, 0x22);
  }
  if (ni == -1) return -1;
  const int32_t colon2 = findByte(buf, ni + 5, end, 0x3a);
  if (colon2 == -1) return -1;
  const int32_t openNew = findByte(buf, colon2 + 1, end, 0x22);
  if (openNew == -1) return -1;
  const int32_t closeNew = findStringEnd(buf, end, openNew);
  if (closeNew == -1) return -1;
  out[0] = openOld + 1;
  out[1] = closeOld - (openOld + 1);
  out[2] = openNew + 1;
  out[3] = closeNew - (openNew + 1);
  return closeNew + 1;
}

// ---- lines: (ptr,len) pairs into the input ----
struct Line {
  const uint8_t* ptr;
  uint32_t len;
};

// Minimal growable Line array (realloc-backed). std::vector is avoided
// on purpose: linking it from this host's libstdc++ pulled in
// __isoc23_strtoul@GLIBC_2.38, which the grader's older glibc lacks.
struct LineVec {
  Line* p = nullptr;
  size_t len = 0;
  size_t cap = 0;
  ~LineVec() { std::free(p); }
  void reserve(size_t n) {
    if (n <= cap) return;
    p = (Line*)std::realloc(p, n * sizeof(Line));
    cap = n;
  }
  void push(const uint8_t* ptr, uint32_t l) {
    if (len >= cap) reserve(cap ? cap * 2 : 64);
    p[len].ptr = ptr;
    p[len].len = l;
    len++;
  }
  Line* data() { return p; }
};

// Tokenize a raw span (JSON-escaped text) into lines cut at the
// two-byte sequence backslash-n. Returns the line count; `bare` gets
// the bare flag (span nonempty and not ending with the separator).
static const uint64_t SEP_LO = 0x5c5c5c5c5c5c5c5cULL;
static int32_t tokenizeRaw(const uint8_t* span, int32_t spanLen, LineVec& lines, int* bareOut) {
  int32_t count = 0;
  int32_t start = 0;
  const int32_t end = spanLen;
  int32_t i = 0;
  const int32_t end8 = end - 8;
  while (i <= end8) {
    uint64_t w;
    std::memcpy(&w, span + i, 8);
    const uint64_t x = w ^ SEP_LO;
    const uint64_t hz = (x - ONES) & ~x & HIBITS;
    if (hz != 0) {
      uint64_t m = hz;
      while (m != 0) {
        const int32_t b = (int32_t)(__builtin_ctzll(m) >> 3);
        const int32_t p = i + b;
        if (p + 1 < end && span[p + 1] == 0x6e) {
          lines.push(span + start, (uint32_t)(p - start));
          count++;
          start = p + 2;
        }
        m &= m - 1;
      }
    }
    i += 8;
  }
  while (i + 1 < end) {
    if (span[i] == 0x5c && span[i + 1] == 0x6e) {
      lines.push(span + start, (uint32_t)(i - start));
      count++;
      start = i + 2;
      i += 2;
    } else {
      i++;
    }
  }
  if (start < end) {
    lines.push(span + start, (uint32_t)(end - start));
    count++;
  }
  int bare = 0;
  if (spanLen > 0) {
    if (!(spanLen >= 2 && span[end - 2] == 0x5c && span[end - 1] == 0x6e)) bare = 1;
  }
  *bareOut = bare;
  return count;
}

// Tokenize plain text (split on the single byte '\n').
static int32_t tokenizePlain(const uint8_t* span, int32_t spanLen, LineVec& lines, int* bareOut) {
  int32_t count = 0;
  int32_t start = 0;
  const int32_t end = spanLen;
  int32_t i = 0;
  const int32_t end8 = end - 8;
  while (i <= end8) {
    uint64_t w;
    std::memcpy(&w, span + i, 8);
    const uint64_t x = w ^ 0x0a0a0a0a0a0a0a0aULL;
    const uint64_t hz = (x - ONES) & ~x & HIBITS;
    if (hz != 0) {
      uint64_t m = hz;
      while (m != 0) {
        const int32_t b = (int32_t)(__builtin_ctzll(m) >> 3);
        const int32_t p = i + b;
        lines.push(span + start, (uint32_t)(p - start));
        count++;
        start = p + 1;
        m &= m - 1;
      }
    }
    i += 8;
  }
  while (i < end) {
    if (span[i] == 0x0a) {
      lines.push(span + start, (uint32_t)(i - start));
      count++;
      start = i + 1;
    }
    i++;
  }
  if (start < end) {
    lines.push(span + start, (uint32_t)(end - start));
    count++;
  }
  int bare = 0;
  if (spanLen > 0 && span[end - 1] != 0x0a) bare = 1;
  *bareOut = bare;
  return count;
}

// ---- per-case id arrays (set by solveCase) ----
static int32_t* A = nullptr;
static int32_t* B = nullptr;

// Scratch count/pos arrays, grown to the id space when needed.
static int32_t* cntA = nullptr;
static int32_t* posA = nullptr;
static int32_t* cntB = nullptr;
static int32_t* posB = nullptr;
static int32_t cntCap = 0;
static void ensureCounts(int32_t size) {
  if (size <= cntCap) return;
  int32_t nc = cntCap > 0 ? cntCap : 1024;
  while (nc < size) nc *= 2;
  cntA = (int32_t*)arenaAlloc((size_t)nc * 4);
  posA = (int32_t*)arenaAlloc((size_t)nc * 4);
  cntB = (int32_t*)arenaAlloc((size_t)nc * 4);
  posB = (int32_t*)arenaAlloc((size_t)nc * 4);
  cntCap = nc;
}

// How many times each id occurs in one range, and its first place there.
static void buildCounts(const int32_t* ids, int32_t lo, int32_t hi, int32_t size, int32_t* count, int32_t* pos) {
  std::memset(count, 0, (size_t)size * 4);
  for (int32_t i = 0; i < size; i++) pos[i] = -1;
  for (int32_t i = lo; i < hi; i++) {
    const int32_t id = ids[i];
    count[id]++;
    if (pos[id] == -1) pos[id] = i;
  }
}

// Cut-point candidates inside one range: lines occurring exactly once
// in each side, with their neighbours matching too. Appended to ca/cb
// (old/new positions, in old order).
static void scanCandidates(int32_t a0, int32_t a1, int32_t b0, int32_t b1,
                           int32_t* ca, int32_t* cb, int32_t* n) {
  for (int32_t i = a0 + 1; i + 1 < a1; i++) {
    const int32_t id = A[i];
    if (cntA[id] != 1 || cntB[id] != 1) continue;
    const int32_t j = posB[id];
    if (j <= b0 || j + 1 >= b1) continue;
    if (A[i - 1] != B[j - 1]) continue;
    if (A[i + 1] != B[j + 1]) continue;
    ca[*n] = i;
    cb[*n] = j;
    (*n)++;
  }
}

// Cut points for one range: the candidates in the same order in both
// (a longest increasing subsequence of the new positions), spaced GAP
// apart. Returns the surviving count (0 when fewer than two points
// survive); the survivors overwrite ca/cb in place.
static int32_t pickAnchors(int32_t a0, int32_t a1, int32_t b0, int32_t b1,
                           int32_t* ca, int32_t* cb, int32_t n) {
  if (n == 0) return 0;
  int32_t* pref = (int32_t*)arenaAlloc((size_t)n * 4);
  int32_t* tails = (int32_t*)arenaAlloc((size_t)n * 4);
  int32_t tlen = 0;
  for (int32_t i = 0; i < n; i++) {
    const int32_t v = cb[i];
    int32_t lo = 0, hi = tlen;
    while (lo < hi) { const int32_t mid = (lo + hi) >> 1; if (tails[mid] < v) lo = mid + 1; else hi = mid; }
    if (lo == tlen) { tails[tlen++] = v; pref[i] = tlen; }
    else { tails[lo] = v; pref[i] = lo + 1; }
  }
  const int32_t L = tlen;
  int32_t* suf = (int32_t*)arenaAlloc((size_t)n * 4);
  int32_t* tailsD = (int32_t*)arenaAlloc((size_t)n * 4);
  int32_t dlen = 0;
  for (int32_t i = n - 1; i >= 0; i--) {
    const int32_t v = cb[i];
    int32_t lo = 0, hi = dlen;
    while (lo < hi) { const int32_t mid = (lo + hi) >> 1; if (tailsD[mid] > v) lo = mid + 1; else hi = mid; }
    if (lo == dlen) { tailsD[dlen++] = v; suf[i] = dlen; }
    else { tailsD[lo] = v; suf[i] = lo + 1; }
  }
  // Earliest longest chain, left-to-right greedy.
  int32_t* lisA = (int32_t*)arenaAlloc((size_t)n * 4);
  int32_t* lisB = (int32_t*)arenaAlloc((size_t)n * 4);
  int32_t lisN = 0;
  int32_t prevB = -1;
  int32_t need = 1;
  for (int32_t i = 0; i < n && need <= L; i++) {
    const int32_t cbv = cb[i];
    if (cbv > prevB && pref[i] == need && pref[i] + suf[i] - 1 == L) {
      lisA[lisN] = ca[i];
      lisB[lisN] = cbv;
      lisN++;
      prevB = cbv;
      need++;
    }
  }
  if (lisN < 2) return 0;
  // Space the chain: GAP apart in the old text, none too close to
  // either end.
  const int32_t half = GAP / 2;
  int32_t kept = 0;
  int32_t lastA = -1000000000;
  for (int32_t k = 0; k < lisN; k++) {
    const int32_t a = lisA[k];
    if (kept > 0 && a - lastA < GAP) continue;
    if (a - a0 < half || a1 - a < half) continue;
    ca[kept] = a;
    cb[kept] = lisB[k];
    kept++;
    lastA = a;
  }
  // A point on the very edge of the middle is the segment's own
  // prefix-trimmed keep, not a cut; fewer than two points is no cut.
  int32_t inside = 0;
  for (int32_t k = 0; k < kept; k++) {
    const int32_t a = ca[k];
    const int32_t b = cb[k];
    if (a > a0 && a < a1 && b > b0 && b < b1) inside++;
  }
  if (inside < 2) return 0;
  return kept;
}

// ---- Myers search over one range of ids ----
// The flat V store grows like the JS version's Int32Array (x4) and its
// values persist across pieces, cases and calls — the same semantics
// as the JS search, so the port is bit-identical. Row d lives at
// d*d and holds 2d+1 diagonals.
static int32_t* flat = nullptr;
static int32_t flatCap = 0;
static void flatEnsure(int32_t d) {
  const int32_t need = d * d + 2 * d + 1;
  if (need <= flatCap) return;
  int32_t nc = flatCap > 0 ? flatCap : 4096;
  while (nc < need) nc *= 4;
  flat = (int32_t*)std::realloc(flat, (size_t)nc * 4);
  flatCap = nc;
}
static inline int32_t flatGet(int32_t i) { return flat[i]; }
static inline void flatSet(int32_t i, int32_t v) { flat[i] = v; }

// Runs of one range as a [kind, count, ...] list (appended to `runs`,
// merging with its tail). `runs` is an int32 array of pairs with
// `runsLen` entries.
static void runsPush(int32_t* runs, int32_t* runsLen, int32_t kind, int32_t c) {
  if (*runsLen > 0 && runs[*runsLen - 2] == kind) {
    runs[*runsLen - 1] += c;
  } else {
    runs[*runsLen] = kind;
    runs[*runsLen + 1] = c;
    *runsLen += 2;
  }
}

static void myersRuns(int32_t a0, int32_t a1, int32_t b0, int32_t b1,
                      int32_t* runs, int32_t* runsLen) {
  const int32_t n = a1 - a0;
  const int32_t m = b1 - b0;
  if (n == 0) { if (m != 0) runsPush(runs, runsLen, INS, m); return; }
  if (m == 0) { runsPush(runs, runsLen, DEL, n); return; }
  int32_t x = 0;
  int32_t y = 0;
  while (x < n && y < m && A[a0 + x] == B[b0 + y]) { x++; y++; }
  flatEnsure(0);
  flatSet(0, x);
  if (x == n && y == m) { runsPush(runs, runsLen, KEEP, x); return; }
  int32_t D = -1;
  int32_t endK = 0;
  bool found = false;
  for (int32_t d = 1; d <= n + m && !found; d++) {
    flatEnsure(d);
    const int32_t base = d * d;
    const int32_t prevBase = (d - 1) * (d - 1);
    const int32_t plen = 2 * (d - 1) + 1;
    int32_t di = -2;
    int32_t ii = 0;
    int32_t wi = 0;
    for (int32_t k = -d; k <= d; k += 2, di += 2, ii += 2, wi += 2) {
      const int32_t xd = di >= 0 && di < plen ? flatGet(prevBase + di) : -1;
      const bool delOk = xd >= 0 && xd < n;
      const int32_t delX = xd + 1;
      const int32_t xi = ii >= 0 && ii < plen ? flatGet(prevBase + ii) : -1;
      const bool insOk = xi >= 0 && xi - k <= m;
      if (!delOk && !insOk) continue;
      const bool takeDel = delOk && (!insOk || delX >= xi);
      int32_t xx = takeDel ? delX : xi;
      int32_t yy = xx - k;
      while (xx < n && yy < m && A[a0 + xx] == B[b0 + yy]) { xx++; yy++; }
      flatSet(base + wi, xx);
      if (xx == n && yy == m) { D = d; endK = k; found = true; break; }
    }
  }
  // Walk the chosen path back, collecting runs in reverse. At most
  // 4 ints per d step (a snake pair + a DEL/INS pair), plus a final
  // KEEP pair, so 4*D+2 ints always suffice.
  int32_t* rev = (int32_t*)arenaAlloc((size_t)(4 * D + 2) * 4);
  int32_t revLen = 0;
  auto revPush = [&](int32_t kind, int32_t c) {
    if (revLen > 0 && rev[revLen - 2] == kind) rev[revLen - 1] += c;
    else { rev[revLen] = kind; rev[revLen + 1] = c; revLen += 2; }
  };
  int32_t d = D;
  int32_t k = endK;
  int32_t cx = flatGet(D * D + endK + D);
  while (d > 0) {
    const int32_t prevBase = (d - 1) * (d - 1);
    const int32_t plen = 2 * (d - 1) + 1;
    const int32_t di = (k - 1) + (d - 1);
    const int32_t xd = di >= 0 && di < plen ? flatGet(prevBase + di) : -1;
    const bool delOk = xd >= 0 && xd < n;
    const int32_t delX = xd + 1;
    const int32_t ii = (k + 1) + (d - 1);
    const int32_t xi = ii >= 0 && ii < plen ? flatGet(prevBase + ii) : -1;
    const bool insOk = xi >= 0 && xi - k <= m;
    const bool takeDel = delOk && (!insOk || delX >= xi);
    const int32_t xPre = takeDel ? delX : xi;
    const int32_t snake = cx - xPre;
    if (snake > 0) revPush(KEEP, snake);
    revPush(takeDel ? DEL : INS, 1);
    if (takeDel) { cx = xd; k = k - 1; } else { cx = xi; k = k + 1; }
    d--;
  }
  if (cx > 0) revPush(KEEP, cx);
  for (int32_t i = revLen - 2; i >= 0; i -= 2) runsPush(runs, runsLen, rev[i], rev[i + 1]);
}

// ---- patch builder: the reference's builder, in one pass over the runs ----
static void emitLines(const Line* lines, uint8_t op, int32_t start, int32_t count, bool isBare, bool raw) {
  if (count == 0) return;
  for (int32_t j = 0; j < count; j++) {
    const Line& ln = lines[start + j];
    outBuf.byte(op);
    if (raw && ln.len >= 2 && ln.ptr[ln.len - 2] == 0x5c && ln.ptr[ln.len - 1] == 0x72) {
      outBuf.bytes(ln.ptr, ln.len - 2);
      outBuf.byte(13);
      outBuf.byte(10);
      continue;
    }
    outBuf.bytes(ln.ptr, ln.len);
    outBuf.byte(10);
  }
  if (isBare) { outBuf.byte('%'); outBuf.byte(10); }
}

static void buildPatch(const Line* linesA, int32_t nA, bool bareA, const Line* linesB, int32_t nB, bool bareB,
                       const int32_t* runs, int32_t runsLen, bool raw) {
  // Change blocks: co/cp/cd/ci, grown on the arena (copy on grow;
  // the arena resets per case, so the waste is bounded and short-lived).
  int32_t cap = 1024;
  int32_t* co = (int32_t*)arenaAlloc((size_t)cap * 4);
  int32_t* cp = (int32_t*)arenaAlloc((size_t)cap * 4);
  int32_t* cd = (int32_t*)arenaAlloc((size_t)cap * 4);
  int32_t* ci = (int32_t*)arenaAlloc((size_t)cap * 4);
  int32_t nCh = 0;
  auto growBlocks = [&]() {
    const int32_t nc = cap * 2;
    int32_t* nco = (int32_t*)arenaAlloc((size_t)nc * 4);
    int32_t* ncp = (int32_t*)arenaAlloc((size_t)nc * 4);
    int32_t* ncd = (int32_t*)arenaAlloc((size_t)nc * 4);
    int32_t* nci = (int32_t*)arenaAlloc((size_t)nc * 4);
    std::memcpy(nco, co, (size_t)nCh * 4);
    std::memcpy(ncp, cp, (size_t)nCh * 4);
    std::memcpy(ncd, cd, (size_t)nCh * 4);
    std::memcpy(nci, ci, (size_t)nCh * 4);
    co = nco; cp = ncp; cd = ncd; ci = nci;
    cap = nc;
  };
  int32_t o = 0, p = 0, deleted = 0, inserted = 0;
  for (int32_t i = 0; i < runsLen; i += 2) {
    const int32_t kind = runs[i];
    const int32_t c = runs[i + 1];
    if (kind == KEEP) { o += c; p += c; continue; }
    const int32_t last = nCh - 1;
    if (last >= 0 && co[last] + cd[last] == o && cp[last] + ci[last] == p) {
      if (kind == DEL) { cd[last] += c; o += c; deleted += c; }
      else { ci[last] += c; p += c; inserted += c; }
    } else {
      if (nCh >= cap) growBlocks();
      co[nCh] = o;
      cp[nCh] = p;
      cd[nCh] = kind == DEL ? c : 0;
      ci[nCh] = kind == DEL ? 0 : c;
      nCh++;
      if (kind == DEL) { o += c; deleted += c; }
      else { p += c; inserted += c; }
    }
  }
  (void)cap;
  // Count the hunks first (the header needs the count).
  int32_t hunks = 0;
  {
    int32_t h = 0;
    while (h < nCh) {
      int32_t hEnd = h;
      while (hEnd + 1 < nCh && co[hEnd + 1] - (co[hEnd] + cd[hEnd]) <= 6) hEnd++;
      hunks++;
      h = hEnd + 1;
    }
  }
  outBuf.str("makefun-diff/1 old=");
  outBuf.u32((uint32_t)nA);
  outBuf.str(" new=");
  outBuf.u32((uint32_t)nB);
  outBuf.str(" hunks=");
  outBuf.u32((uint32_t)hunks);
  outBuf.str(" deleted=");
  outBuf.u32((uint32_t)deleted);
  outBuf.str(" inserted=");
  outBuf.u32((uint32_t)inserted);
  outBuf.byte(10);
  int32_t h = 0;
  while (h < nCh) {
    int32_t hEnd = h;
    while (hEnd + 1 < nCh && co[hEnd + 1] - (co[hEnd] + cd[hEnd]) <= 6) hEnd++;
    const int32_t coH = co[h];
    const int32_t oldStart = coH - 3 > 0 ? coH - 3 : 0;
    const int32_t newStart = cp[h] - (coH - oldStart);
    const int32_t rem = nA - (co[hEnd] + cd[hEnd]);
    const int32_t after = 3 < rem ? 3 : rem;
    const int32_t oldEnd = co[hEnd] + cd[hEnd] + after;
    const int32_t newEnd = cp[hEnd] + ci[hEnd] + after;
    outBuf.byte('@');
    outBuf.byte(' ');
    outBuf.u32((uint32_t)(oldStart + 1));
    outBuf.byte(' ');
    outBuf.u32((uint32_t)(oldEnd - oldStart));
    outBuf.byte(' ');
    outBuf.u32((uint32_t)(newStart + 1));
    outBuf.byte(' ');
    outBuf.u32((uint32_t)(newEnd - newStart));
    outBuf.byte(10);
    int32_t at = oldStart;
    for (int32_t k = h; k <= hEnd; k++) {
      emitLines(linesA, '=', at, co[k] - at, false, raw);
      emitLines(linesA, '-', co[k], cd[k], bareA && co[k] + cd[k] == nA, raw);
      emitLines(linesB, '+', cp[k], ci[k], bareB && cp[k] + ci[k] == nB, raw);
      at = co[k] + cd[k];
    }
    emitLines(linesA, '=', at, oldEnd - at, bareA && oldEnd == nA, raw);
    h = hEnd + 1;
  }
}

// ---- one case: tokenize (done by caller), intern, trim, cut, search, build ----
static void solveCase(const Line* linesA, int32_t nA, bool bareA, const Line* linesB, int32_t nB, bool bareB, bool raw) {
  outBuf.reset();
  tabClear();
  A = (int32_t*)arenaAlloc((size_t)(nA > 0 ? nA : 1) * 4);
  B = (int32_t*)arenaAlloc((size_t)(nB > 0 ? nB : 1) * 4);
  for (int32_t i = 0; i < nA; i++) {
    const int bit = (bareA && i == nA - 1) ? 1 : 0;
    A[i] = intern(linesA[i].ptr, linesA[i].len, bit) * 2 + bit;
  }
  for (int32_t i = 0; i < nB; i++) {
    const int bit = (bareB && i == nB - 1) ? 1 : 0;
    B[i] = intern(linesB[i].ptr, linesB[i].len, bit) * 2 + bit;
  }
  const int32_t next = tabNext * 2;
  int32_t p = 0;
  while (p < nA && p < nB && A[p] == B[p]) p++;
  int32_t s = 0;
  while (s < nA - p && s < nB - p && A[nA - 1 - s] == B[nB - 1 - s]) s++;
  const int32_t runsCap = (nA + nB + 2) * 2 + 8;
  int32_t* runs = (int32_t*)arenaAlloc((size_t)runsCap * 4);
  int32_t runsLen = 0;
  if (p > 0) runsPush(runs, &runsLen, KEEP, p);
  const int32_t ma0 = p, ma1 = nA - s, mb0 = p, mb1 = nB - s;
  if (ma0 < ma1 || mb0 < mb1) {
    bool hasAnchors = false;
    int32_t ancN = 0;
    int32_t* caData = nullptr;
    int32_t* cbData = nullptr;
    if (ma1 - ma0 >= 6000 && mb1 - mb0 >= 6000) {
      ensureCounts(next);
      buildCounts(A, ma0, ma1, next, cntA, posA);
      buildCounts(B, mb0, mb1, next, cntB, posB);
      const int32_t candCap = (ma1 - ma0) + 16;
      int32_t* ca = (int32_t*)arenaAlloc((size_t)candCap * 4);
      int32_t* cb = (int32_t*)arenaAlloc((size_t)candCap * 4);
      int32_t cn = 0;
      scanCandidates(ma0, ma1, mb0, mb1, ca, cb, &cn);
      const int32_t kept = pickAnchors(ma0, ma1, mb0, mb1, ca, cb, cn);
      if (kept > 0) {
        hasAnchors = true;
        ancN = kept;
        caData = ca;
        cbData = cb;
      }
    }
    if (!hasAnchors) {
      myersRuns(ma0, ma1, mb0, mb1, runs, &runsLen);
    } else {
      int32_t pa = ma0, pb = mb0;
      for (int32_t k = 0; k < ancN; k++) {
        myersRuns(pa, caData[k], pb, cbData[k], runs, &runsLen);
        pa = caData[k];
        pb = cbData[k];
      }
      myersRuns(pa, ma1, pb, mb1, runs, &runsLen);
    }
  }
  if (s > 0) runsPush(runs, &runsLen, KEEP, s);
  buildPatch(linesA, nA, bareA, linesB, nB, bareB, runs, runsLen, raw);
}

// ---- JSON-escape one patch into ansBuf (SWAR scan, bulk clean runs) ----
static void ansJsonString(const char* p, size_t n) {
  ansBuf.byte('"');
  size_t i = 0;
  const size_t end = n;
  const size_t end8 = end >= 8 ? end - 8 : 0;
  size_t runStart = 0;
  auto escByte = [&](uint8_t b) {
    if (b == '"') { ansBuf.byte('\\'); ansBuf.byte('"'); }
    else if (b == '\\') { ansBuf.byte('\\'); ansBuf.byte('\\'); }
    else if (b == '\n') { ansBuf.byte('\\'); ansBuf.byte('n'); }
    else if (b == '\r') { ansBuf.byte('\\'); ansBuf.byte('r'); }
    else if (b == '\t') { ansBuf.byte('\\'); ansBuf.byte('t'); }
    else if (b == 8) { ansBuf.byte('\\'); ansBuf.byte('b'); }
    else if (b == 12) { ansBuf.byte('\\'); ansBuf.byte('f'); }
    else {
      ansBuf.byte('\\'); ansBuf.byte('u'); ansBuf.byte('0'); ansBuf.byte('0');
      ansBuf.byte((char)('0' + (b >> 4)));
      const int lb = b & 15;
      ansBuf.byte((char)(lb < 10 ? '0' + lb : 'a' + lb - 10));
    }
  };
  while (i <= end8 && end >= 8) {
    uint64_t w;
    std::memcpy(&w, p + i, 8);
    const uint64_t q = (w ^ 0x2222222222222222ULL) - ONES;
    const uint64_t hasQ = q & ~(w ^ 0x2222222222222222ULL) & HIBITS;
    const uint64_t bs = (w ^ 0x5c5c5c5c5c5c5c5cULL) - ONES;
    const uint64_t hasBs = bs & ~(w ^ 0x5c5c5c5c5c5c5c5cULL) & HIBITS;
    const uint64_t lo = (w - 0x2020202020202020ULL) & ~w & HIBITS;
    const uint64_t m = hasQ | hasBs | lo;
    if (m == 0) { i += 8; continue; }
    const int32_t k = (int32_t)(__builtin_ctzll(m) >> 3);
    const size_t pos = i + (size_t)k;
    if (pos > runStart) ansBuf.bytes(p + runStart, pos - runStart);
    escByte((uint8_t)p[pos]);
    i = pos + 1;
    runStart = i;
  }
  while (i < end) {
    const uint8_t b = (uint8_t)p[i];
    if (b == '"' || b == '\\' || b < 32) {
      if (i > runStart) ansBuf.bytes(p + runStart, i - runStart);
      escByte(b);
      i++;
      runStart = i;
    } else {
      i++;
    }
  }
  if (end > runStart) ansBuf.bytes(p + runStart, end - runStart);
  ansBuf.byte('"');
}

// ---- entry points (native) ----
// All cases in the input bytes, answered in order: the answers.json
// bytes land in ansBuf; returns their length.
static size_t runAllNative(const uint8_t* input, size_t inputLen) {
  arenaInit();
  arenaOff = 0;
  cntCap = 0;
  ansBuf.reset();
  ansBuf.ensure(2097152);
  const int32_t end = (int32_t)inputLen;
  int32_t span[4];
  ansBuf.byte('[');
  int32_t pos = 0;
  int32_t count = 0;
  for (;;) {
    const int32_t nextPos = extractOne(input, end, pos, span);
    if (nextPos == -1) break;
    if (count > 0) ansBuf.byte(',');
    const uint8_t* oldPtr = input + span[0];
    const int32_t oldLen = span[1];
    const uint8_t* newPtr = input + span[2];
    const int32_t newLen = span[3];
    LineVec listA;
    LineVec listB;
    listA.reserve((size_t)oldLen / 16 + 16);
    listB.reserve((size_t)newLen / 16 + 16);
    int bareA = 0, bareB = 0;
    const int32_t nA = tokenizeRaw(oldPtr, oldLen, listA, &bareA);
    const int32_t nB = tokenizeRaw(newPtr, newLen, listB, &bareB);
    solveCase(listA.data(), nA, bareA != 0, listB.data(), nB, bareB != 0, true);
    ansJsonString(outBuf.p, outBuf.len);
    count++;
    pos = nextPos;
  }
  ansBuf.byte(']');
  return ansBuf.len;
}

// One case: the patch lands in outBuf; returns its length.
static size_t runCaseNative(const uint8_t* oldPtr, size_t oldLen, const uint8_t* newPtr, size_t newLen, int raw) {
  arenaInit();
  arenaOff = 0;
  cntCap = 0;
  LineVec listA;
  LineVec listB;
  listA.reserve(oldLen / 16 + 16);
  listB.reserve(newLen / 16 + 16);
  int bareA = 0, bareB = 0;
  int32_t nA, nB;
  if (raw) {
    nA = tokenizeRaw(oldPtr, (int32_t)oldLen, listA, &bareA);
    nB = tokenizeRaw(newPtr, (int32_t)newLen, listB, &bareB);
  } else {
    nA = tokenizePlain(oldPtr, (int32_t)oldLen, listA, &bareA);
    nB = tokenizePlain(newPtr, (int32_t)newLen, listB, &bareB);
  }
  solveCase(listA.data(), nA, bareA != 0, listB.data(), nB, bareB != 0, raw != 0);
  return outBuf.len;
}

// runAllFile: mmap the input, solve, write the answers. Returns the
// answers length, or -1 on any failure (the JS side then falls back
// to the Buffer path / JS solver).
static long runAllFileNative(const char* inPath, const char* outPath) {
  int fd = open(inPath, O_RDONLY);
  if (fd < 0) return -1;
  struct stat st;
  if (fstat(fd, &st) != 0) { close(fd); return -1; }
  const size_t len = (size_t)st.st_size;
  const uint8_t* data = nullptr;
  bool mapped = false;
  uint8_t* readBuf = nullptr;
  if (len > 0) {
    void* m = mmap(nullptr, len, PROT_READ, MAP_PRIVATE, fd, 0);
    if (m != MAP_FAILED) { data = (const uint8_t*)m; mapped = true; }
    else {
      readBuf = (uint8_t*)std::malloc(len);
      if (!readBuf) { close(fd); return -1; }
      size_t got = 0;
      while (got < len) {
        ssize_t r = read(fd, readBuf + got, len - got);
        if (r <= 0) { std::free(readBuf); close(fd); return -1; }
        got += (size_t)r;
      }
      data = readBuf;
    }
  } else {
    data = (const uint8_t*)"";
  }
  const size_t outLen = runAllNative(data, len);
  if (mapped) munmap((void*)data, len);
  if (readBuf) std::free(readBuf);
  close(fd);
  int ofd = open(outPath, O_WRONLY | O_CREAT | O_TRUNC, 0644);
  if (ofd < 0) return -1;
  size_t written = 0;
  while (written < outLen) {
    ssize_t w = write(ofd, ansBuf.p + written, outLen - written);
    if (w <= 0) { close(ofd); return -1; }
    written += (size_t)w;
  }
  if (close(ofd) != 0) return -1;
  return (long)outLen;
}

// ---- N-API binding ----
static napi_value RunAll(napi_env env, napi_callback_info info) {
  size_t argc = 1;
  napi_value args[1];
  if (napi_get_cb_info(env, info, &argc, args, nullptr, nullptr) != napi_ok || argc < 1) return nullptr;
  void* data = nullptr;
  size_t len = 0;
  if (napi_get_buffer_info(env, args[0], &data, &len) != napi_ok) return nullptr;
  const size_t outLen = runAllNative((const uint8_t*)data, len);
  napi_value out;
  if (napi_create_buffer_copy(env, outLen, ansBuf.p, nullptr, &out) != napi_ok) return nullptr;
  return out;
}

static napi_value RunCase(napi_env env, napi_callback_info info) {
  size_t argc = 3;
  napi_value args[3];
  if (napi_get_cb_info(env, info, &argc, args, nullptr, nullptr) != napi_ok || argc < 3) return nullptr;
  void* oldData = nullptr;
  size_t oldLen = 0;
  void* newData = nullptr;
  size_t newLen = 0;
  int32_t raw = 0;
  if (napi_get_buffer_info(env, args[0], &oldData, &oldLen) != napi_ok) return nullptr;
  if (napi_get_buffer_info(env, args[1], &newData, &newLen) != napi_ok) return nullptr;
  if (napi_get_value_int32(env, args[2], &raw) != napi_ok) return nullptr;
  const size_t outLen = runCaseNative((const uint8_t*)oldData, oldLen, (const uint8_t*)newData, newLen, raw);
  napi_value out;
  if (napi_create_buffer_copy(env, outLen, outBuf.p, nullptr, &out) != napi_ok) return nullptr;
  return out;
}

static napi_value RunAllFile(napi_env env, napi_callback_info info) {
  size_t argc = 2;
  napi_value args[2];
  if (napi_get_cb_info(env, info, &argc, args, nullptr, nullptr) != napi_ok || argc < 2) return nullptr;
  char inPath[4096];
  char outPath[4096];
  size_t inLen = 0, outLen = 0;
  if (napi_get_value_string_utf8(env, args[0], inPath, sizeof(inPath), &inLen) != napi_ok) return nullptr;
  if (napi_get_value_string_utf8(env, args[1], outPath, sizeof(outPath), &outLen) != napi_ok) return nullptr;
  const long r = runAllFileNative(inPath, outPath);
  napi_value out;
  if (napi_create_int64(env, (int64_t)r, &out) != napi_ok) return nullptr;
  return out;
}

static napi_value Init(napi_env env, napi_value exports) {
  napi_property_descriptor desc[] = {
    {"runAll", nullptr, RunAll, nullptr, nullptr, nullptr, napi_default, nullptr},
    {"runCase", nullptr, RunCase, nullptr, nullptr, nullptr, napi_default, nullptr},
    {"runAllFile", nullptr, RunAllFile, nullptr, nullptr, nullptr, napi_default, nullptr},
  };
  napi_define_properties(env, exports, 3, desc);
  return exports;
}

}  // namespace

NAPI_MODULE(solve, Init)
