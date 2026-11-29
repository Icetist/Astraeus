// A deflate encoder for the shelf's zips: lz77 along hash chains, one dynamic huffman block per chunk, a stored block
// whenever that comes out smaller. Tuned for speed over the last few percent: zips are made while someone waits.
#include "deflate.h"

#include <algorithm>
#include <cstring>

namespace sys::deflate {

namespace {

constexpr size_t kWindow = 32768;
constexpr size_t kChunk = 256 * 1024; // one block: big enough for good tables, small enough to stay in cache
constexpr size_t kMinMatch = 3, kMaxMatch = 258;
constexpr size_t kTooFar = 4096; // a 3-byte match further back costs more than three literals
constexpr int kHashBits = 15;
constexpr int kChain = 8; // candidates tried per position: more finds longer matches, slower
constexpr size_t kHashLen = 4; // bytes hashed: four makes far fewer false candidates than three
constexpr size_t kNice = 64; // a match this long is taken without looking further
constexpr int kMaxBits = 15, kMaxClBits = 7;
constexpr size_t kStoredMax = 65535;
constexpr int kLitN = 286, kDistN = 30, kClN = 19, kEnd = 256;
constexpr uint32_t kMatch = 1u << 31;

const uint16_t kLenBase[29] = {3, 4, 5, 6, 7, 8, 9, 10, 11, 13, 15, 17, 19, 23, 27, 31, 35, 43, 51, 59, 67, 83, 99, 115, 131, 163, 195, 227, 258};
const uint8_t kLenExtra[29] = {0, 0, 0, 0, 0, 0, 0, 0, 1, 1, 1, 1, 2, 2, 2, 2, 3, 3, 3, 3, 4, 4, 4, 4, 5, 5, 5, 5, 0};
const uint16_t kDistBase[30] = {1, 2, 3, 4, 5, 7, 9, 13, 17, 25, 33, 49, 65, 97, 129, 193, 257, 385, 513, 769, 1025, 1537, 2049, 3073, 4097, 6145, 8193, 12289, 16385, 24577};
const uint8_t kDistExtra[30] = {0, 0, 0, 0, 1, 1, 2, 2, 3, 3, 4, 4, 5, 5, 6, 6, 7, 7, 8, 8, 9, 9, 10, 10, 11, 11, 12, 12, 13, 13};
const uint8_t kClOrder[kClN] = {16, 17, 18, 0, 8, 7, 9, 6, 10, 5, 11, 4, 12, 3, 13, 2, 14, 1, 15};
const uint8_t kClExtra[3] = {2, 3, 7}; // codes 16, 17, 18

struct Tables {
    uint8_t lenCode[kMaxMatch + 1] = {}; // a match length to its code, less 257
    uint8_t distCode[512] = {}; // d-1 below 256 directly, else 256 + (d-1)/128
    uint32_t crc[8][256] = {};
    Tables() {
        for (int c = 0; c < 28; ++c)
            for (int l = kLenBase[c]; l < kLenBase[c] + (1 << kLenExtra[c]); ++l) lenCode[l] = (uint8_t)c;
        lenCode[kMaxMatch] = 28; // 258 has its own code
        for (int c = 0; c < kDistN; ++c)
            for (int d = kDistBase[c]; d < kDistBase[c] + (1 << kDistExtra[c]); ++d) {
                int dd = d - 1;
                distCode[dd < 256 ? dd : 256 + (dd >> 7)] = (uint8_t)c;
            }
        for (uint32_t i = 0; i < 256; ++i) {
            uint32_t c = i;
            for (int k = 0; k < 8; ++k) c = c & 1 ? 0xEDB88320u ^ (c >> 1) : c >> 1;
            crc[0][i] = c;
        }
        for (int k = 1; k < 8; ++k)
            for (int i = 0; i < 256; ++i) crc[k][i] = (crc[k - 1][i] >> 8) ^ crc[0][crc[k - 1][i] & 0xFF];
    }
};

const Tables& T() {
    static const Tables t;
    return t;
}

int DistCode(uint32_t d) {
    uint32_t dd = d - 1;
    return T().distCode[dd < 256 ? dd : 256 + (dd >> 7)];
}

uint32_t Hash(const uint8_t* p) {
    uint32_t v;
    memcpy(&v, p, 4);
    return (v * 2654435761u) >> (32 - kHashBits);
}

void Lengths(const uint32_t* freq, int n, int maxBits, uint8_t* len) { // huffman code lengths, none longer than maxBits
    std::fill(len, len + n, (uint8_t)0);
    int syms[kLitN];
    int m = 0;
    for (int i = 0; i < n; ++i)
        if (freq[i]) syms[m++] = i;
    if (m == 0) return;
    if (m == 1) {
        len[syms[0]] = 1;
        return;
    }
    std::stable_sort(syms, syms + m, [&](int a, int b) { return freq[a] < freq[b]; });
    uint64_t w[2 * kLitN];
    int parent[2 * kLitN], depth[2 * kLitN];
    for (int i = 0; i < m; ++i) w[i] = freq[syms[i]];
    int leaf = 0, node = m;
    for (int k = m; k < 2 * m - 1; ++k) { // two queues: the leaves by weight, and the made nodes, which come out in order too
        auto pick = [&] { return leaf < m && (node >= k || w[leaf] <= w[node]) ? leaf++ : node++; };
        int a = pick(), b = pick();
        w[k] = w[a] + w[b];
        parent[a] = parent[b] = k;
    }
    depth[2 * m - 2] = 0;
    for (int k = 2 * m - 3; k >= 0; --k) depth[k] = depth[parent[k]] + 1;
    int count[33] = {};
    for (int i = 0; i < m; ++i) ++count[(std::min)(depth[i], 32)];
    for (int i = maxBits + 1; i <= 32; ++i) count[maxBits] += count[i], count[i] = 0; // too deep: folded in, then the kraft sum mended
    uint32_t total = 0;
    for (int i = maxBits; i > 0; --i) total += (uint32_t)count[i] << (maxBits - i);
    while (total != (1u << maxBits)) {
        --count[maxBits];
        for (int i = maxBits - 1; i > 0; --i)
            if (count[i]) {
                --count[i];
                count[i + 1] += 2;
                break;
            }
        --total;
    }
    int at = 0; // the rarest get the longest codes
    for (int l = maxBits; l > 0; --l)
        for (int c = 0; c < count[l]; ++c) len[syms[at++]] = (uint8_t)l;
}

void Codes(const uint8_t* len, int n, uint16_t* code) { // canonical, bit-reversed: deflate writes them low bit first
    int count[kMaxBits + 1] = {}, next[kMaxBits + 1] = {};
    for (int i = 0; i < n; ++i) ++count[len[i]];
    count[0] = 0;
    for (int b = 1, c = 0; b <= kMaxBits; ++b) {
        c = (c + count[b - 1]) << 1;
        next[b] = c;
    }
    for (int i = 0; i < n; ++i) {
        if (!len[i]) continue;
        uint32_t c = (uint32_t)next[len[i]]++, r = 0;
        for (int k = 0; k < len[i]; ++k) r = r << 1 | (c >> k & 1);
        code[i] = (uint16_t)r;
    }
}

}

uint32_t Crc(uint32_t crc, const void* data, size_t n) { // eight bytes a step
    const auto& t = T().crc;
    const uint8_t* p = (const uint8_t*)data;
    crc = ~crc;
    for (; n >= 8; p += 8, n -= 8) {
        uint32_t a, b;
        memcpy(&a, p, 4);
        memcpy(&b, p + 4, 4);
        a ^= crc;
        crc = t[7][a & 0xFF] ^ t[6][a >> 8 & 0xFF] ^ t[5][a >> 16 & 0xFF] ^ t[4][a >> 24] ^ t[3][b & 0xFF] ^ t[2][b >> 8 & 0xFF] ^ t[1][b >> 16 & 0xFF] ^ t[0][b >> 24];
    }
    while (n--) crc = t[0][(crc ^ *p++) & 0xFF] ^ (crc >> 8);
    return ~crc;
}

void Encoder::Bits(uint32_t v, int n, std::string& out) {
    acc |= (uint64_t)v << held;
    held += n;
    while (held >= 8) {
        out.push_back((char)(uint8_t)acc);
        acc >>= 8;
        held -= 8;
    }
}

void Encoder::Align(std::string& out) {
    if (held) Bits(0, 8 - held, out);
}

void Encoder::Put(const uint8_t* data, size_t n, bool last, std::string& out) {
    buf.insert(buf.end(), data, data + n);
    while (buf.size() - pend > kChunk || (!last && buf.size() - pend == kChunk)) {
        Block(pend, kChunk, false, out);
        pend += kChunk;
    }
    if (last) {
        Block(pend, buf.size() - pend, true, out);
        pend = buf.size();
        Align(out);
    }
    if (pend > kWindow) { // only the window is kept behind what's waiting
        size_t cut = pend - kWindow;
        buf.erase(buf.begin(), buf.begin() + (ptrdiff_t)cut);
        pend -= cut;
    }
}

void Encoder::Block(size_t at, size_t n, bool final, std::string& out) {
    const uint8_t* b = buf.data();
    size_t lo = at - (std::min)(at, kWindow), end = at + n;
    head.assign((size_t)1 << kHashBits, -1);
    prev.assign(kWindow, -1);
    auto insert = [&](size_t i) {
        uint32_t h = Hash(b + i);
        prev[i & (kWindow - 1)] = head[h];
        head[h] = (int32_t)i;
    };
    for (size_t i = lo; i < at && i + kHashLen <= end; ++i) insert(i); // the window, so the first bytes find matches too
    syms.clear();
    uint32_t lit[kLitN] = {}, dist[kDistN] = {};
    for (size_t i = at; i < end;) {
        size_t best = 0, from = 0;
        if (i + kHashLen <= end) {
            size_t most = (std::min)(kMaxMatch, end - i);
            int32_t c = head[Hash(b + i)];
            for (int tries = kChain; c >= 0 && tries-- > 0;) {
                size_t d = i - (size_t)c;
                if (d > kWindow) break;
                if (b[c + best] == b[i + best] && b[c] == b[i]) {
                    size_t l = 0;
                    while (l < most && b[c + l] == b[i + l]) ++l;
                    if (l > best) {
                        best = l, from = d;
                        if (l >= kNice || l == most) break;
                    }
                }
                int32_t next = prev[(size_t)c & (kWindow - 1)];
                if (next >= c) break; // the slot was reused by a newer position: the chain ends here
                c = next;
            }
            insert(i);
        }
        if (best >= kMinMatch && !(best == kMinMatch && from > kTooFar)) {
            syms.push_back(kMatch | (uint32_t)(best - kMinMatch) << 16 | (uint32_t)(from - 1));
            ++lit[257 + T().lenCode[best]];
            ++dist[DistCode((uint32_t)from)];
            for (size_t k = 1; k < best && i + k + kHashLen <= end; ++k) insert(i + k);
            i += best;
        } else {
            syms.push_back(b[i]);
            ++lit[b[i]];
            ++i;
        }
    }
    lit[kEnd] = 1;

    uint8_t llen[kLitN], dlen[kDistN];
    Lengths(lit, kLitN, kMaxBits, llen);
    Lengths(dist, kDistN, kMaxBits, dlen);
    if (std::all_of(dlen, dlen + kDistN, [](uint8_t l) { return l == 0; })) dlen[0] = 1; // one distance code at least, even unused
    int hlit = kLitN, hdist = kDistN;
    while (hlit > 257 && !llen[hlit - 1]) --hlit;
    while (hdist > 1 && !dlen[hdist - 1]) --hdist;
    uint8_t all[kLitN + kDistN];
    memcpy(all, llen, (size_t)hlit);
    memcpy(all + hlit, dlen, (size_t)hdist);
    int total = hlit + hdist;
    uint16_t rle[kLitN + kDistN]; // a code length symbol, its repeat count above
    int rn = 0;
    uint32_t cl[kClN] = {};
    auto push = [&](int sym, int extra) {
        rle[rn++] = (uint16_t)(sym | extra << 8);
        ++cl[sym];
    };
    for (int i = 0; i < total;) {
        uint8_t v = all[i];
        int run = 1;
        while (i + run < total && all[i + run] == v) ++run;
        i += run;
        if (v == 0) {
            for (; run >= 11; run -= (std::min)(run, 138)) push(18, (std::min)(run, 138) - 11);
            if (run >= 3) push(17, run - 3), run = 0;
        } else {
            push(v, 0);
            --run;
            for (; run >= 3; run -= (std::min)(run, 6)) push(16, (std::min)(run, 6) - 3);
        }
        while (run-- > 0) push(v, 0);
    }
    uint8_t cllen[kClN];
    Lengths(cl, kClN, kMaxClBits, cllen);
    int hclen = kClN;
    while (hclen > 4 && !cllen[kClOrder[hclen - 1]]) --hclen;

    uint64_t cost = 3 + 5 + 5 + 4 + 3 * (uint64_t)hclen; // the dynamic block, in bits, against storing it as is
    for (int k = 0; k < rn; ++k) {
        int s = rle[k] & 0xFF;
        cost += cllen[s] + (s >= 16 ? kClExtra[s - 16] : 0);
    }
    for (int s = 0; s < kLitN; ++s) cost += (uint64_t)lit[s] * (llen[s] + (s > kEnd ? kLenExtra[s - 257] : 0));
    for (int s = 0; s < kDistN; ++s) cost += (uint64_t)dist[s] * (dlen[s] + kDistExtra[s]);
    uint64_t stored = (uint64_t)n * 8 + ((n + kStoredMax - 1) / kStoredMax + 1) * 40;
    if (cost >= stored || n == 0) { // nothing at all: a lone end code is a code some readers refuse
        size_t done = 0;
        do { // in pieces of at most 64k, an empty one when there's nothing
            size_t len = (std::min)(kStoredMax, n - done);
            Bits(final && done + len == n ? 1 : 0, 1, out);
            Bits(0, 2, out);
            Align(out);
            Bits((uint32_t)len, 16, out);
            Bits((uint32_t)~len & 0xFFFF, 16, out);
            out.append((const char*)b + at + done, len);
            done += len;
        } while (done < n);
        return;
    }

    uint16_t lcode[kLitN], dcode[kDistN], clcode[kClN];
    Codes(llen, kLitN, lcode);
    Codes(dlen, kDistN, dcode);
    Codes(cllen, kClN, clcode);
    Bits(final ? 1 : 0, 1, out);
    Bits(2, 2, out);
    Bits((uint32_t)(hlit - 257), 5, out);
    Bits((uint32_t)(hdist - 1), 5, out);
    Bits((uint32_t)(hclen - 4), 4, out);
    for (int k = 0; k < hclen; ++k) Bits(cllen[kClOrder[k]], 3, out);
    for (int k = 0; k < rn; ++k) {
        int s = rle[k] & 0xFF;
        Bits(clcode[s], cllen[s], out);
        if (s >= 16) Bits(rle[k] >> 8, kClExtra[s - 16], out);
    }
    for (uint32_t s : syms) {
        if (!(s & kMatch)) {
            Bits(lcode[s], llen[s], out);
            continue;
        }
        uint32_t len = (s >> 16 & 0xFF) + kMinMatch, d = (s & 0xFFFF) + 1;
        int lc = T().lenCode[len], dc = DistCode(d);
        Bits(lcode[257 + lc], llen[257 + lc], out);
        if (kLenExtra[lc]) Bits(len - kLenBase[lc], kLenExtra[lc], out);
        Bits(dcode[dc], dlen[dc], out);
        if (kDistExtra[dc]) Bits(d - kDistBase[dc], kDistExtra[dc], out);
    }
    Bits(lcode[kEnd], llen[kEnd], out);
}

}
