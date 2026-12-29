// Minimal SHA-1, HMAC-SHA1 and the WPA2 key derivation.
#pragma once
static inline uint32_t rol(uint32_t x, int n) { return (x << n) | (x >> (32 - n)); }

static void sha1(const uint8_t *msg, size_t len, uint8_t out[20]) {
    uint32_t h[5] = { 0x67452301, 0xEFCDAB89, 0x98BADCFE, 0x10325476, 0xC3D2E1F0 };
    size_t total = ((len + 8) / 64 + 1) * 64;
    for (size_t off = 0; off < total; off += 64) {
        uint8_t b[64];
        for (int i = 0; i < 64; i++) {
            size_t p = off + i;
            b[i] = p < len ? msg[p] : p == len ? 0x80 : 0;
            if (p >= total - 8) b[i] = (uint8_t)(((uint64_t)len * 8) >> (8 * (total - 1 - p)));
        }
        uint32_t w[80];
        for (int i = 0; i < 16; i++)
            w[i] = (uint32_t)b[4*i] << 24 | b[4*i+1] << 16 | b[4*i+2] << 8 | b[4*i+3];
        for (int i = 16; i < 80; i++) w[i] = rol(w[i-3] ^ w[i-8] ^ w[i-14] ^ w[i-16], 1);
        uint32_t a = h[0], c = h[2], d = h[3], e = h[4], bb = h[1];
        for (int i = 0; i < 80; i++) {
            uint32_t f, k;
            if (i < 20)      { f = (bb & c) | (~bb & d);            k = 0x5A827999; }
            else if (i < 40) { f = bb ^ c ^ d;                      k = 0x6ED9EBA1; }
            else if (i < 60) { f = (bb & c) | (bb & d) | (c & d);   k = 0x8F1BBCDC; }
            else             { f = bb ^ c ^ d;                      k = 0xCA62C1D6; }
            uint32_t t = rol(a, 5) + f + e + k + w[i];
            e = d; d = c; c = rol(bb, 30); bb = a; a = t;
        }
        h[0] += a; h[1] += bb; h[2] += c; h[3] += d; h[4] += e;
    }
    for (int i = 0; i < 20; i++) out[i] = (uint8_t)(h[i/4] >> (24 - 8 * (i % 4)));
}

// key <= 64 bytes, message <= 256 bytes
static void hmacSha1(const uint8_t *key, int klen, const uint8_t *msg, int mlen, uint8_t out[20]) {
    uint8_t in[64 + 256], o[64 + 20];
    for (int i = 0; i < 64; i++) {
        uint8_t k = i < klen ? key[i] : 0;
        in[i] = k ^ 0x36; o[i] = k ^ 0x5c;
    }
    memcpy(in + 64, msg, mlen);
    sha1(in, 64 + mlen, o + 64);
    sha1(o, 84, out);
}

// 48 bytes: signing key, key-wrapping key, traffic key
static void derivePtk(const uint8_t pmk[32], const uint8_t *aa, const uint8_t *spa,
                      const uint8_t *an, const uint8_t *sn, uint8_t ptk[48]) {
    uint8_t d[100], out[20];
    memcpy(d, "Pairwise key expansion", 23);
    bool a = memcmp(aa, spa, 6) < 0, n = memcmp(an, sn, 32) < 0;
    memcpy(d + 23, a ? aa : spa, 6);  memcpy(d + 29, a ? spa : aa, 6);
    memcpy(d + 35, n ? an : sn, 32);  memcpy(d + 67, n ? sn : an, 32);
    for (int i = 0; i < 3; i++) {
        d[99] = i;
        hmacSha1(pmk, 32, d, 100, out);
        memcpy(ptk + 20 * i, out, i < 2 ? 20 : 8);
    }
}
