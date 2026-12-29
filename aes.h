// AES-128, CCM (WPA2 packet encryption) and AES key unwrap.
#pragma once
struct Aes { uint8_t rk[176]; uint8_t sbox[256], inv[256]; };
static inline uint8_t xt(uint8_t x) { return (uint8_t)((x << 1) ^ ((x >> 7) * 0x1b)); }
static uint8_t gmul(uint8_t a, uint8_t b) { uint8_t r = 0; while (b) { if (b & 1) r ^= a; a = xt(a); b >>= 1; } return r; }

static void aesInit(Aes &a, const uint8_t key[16]) {
    uint8_t p = 1, q = 1;
    do {  // build the S-box
        p = p ^ xt(p);
        q ^= q << 1; q ^= q << 2; q ^= q << 4; if (q & 0x80) q ^= 0x09;
        uint8_t x = q ^ (uint8_t)(q << 1 | q >> 7) ^ (uint8_t)(q << 2 | q >> 6)
                      ^ (uint8_t)(q << 3 | q >> 5) ^ (uint8_t)(q << 4 | q >> 4);
        a.sbox[p] = x ^ 0x63;
    } while (p != 1);
    a.sbox[0] = 0x63;
    for (int i = 0; i < 256; i++) a.inv[a.sbox[i]] = i;
    memcpy(a.rk, key, 16);
    uint8_t rc = 1;
    for (int i = 16; i < 176; i += 4) {
        uint8_t t[4]; memcpy(t, a.rk + i - 4, 4);
        if (i % 16 == 0) {
            uint8_t f = t[0];
            t[0] = a.sbox[t[1]] ^ rc; t[1] = a.sbox[t[2]]; t[2] = a.sbox[t[3]]; t[3] = a.sbox[f];
            rc = xt(rc);
        }
        for (int k = 0; k < 4; k++) a.rk[i + k] = a.rk[i - 16 + k] ^ t[k];
    }
}

static void aesEnc(const Aes &a, const uint8_t in[16], uint8_t out[16]) {
    uint8_t s[16], t[16];
    for (int i = 0; i < 16; i++) s[i] = in[i] ^ a.rk[i];
    for (int r = 1; r <= 10; r++) {
        for (int i = 0; i < 16; i++) t[i] = a.sbox[s[(i + 4 * (i % 4)) % 16]];
        if (r < 10) for (int c = 0; c < 16; c += 4) {
            uint8_t x = t[c] ^ t[c+1] ^ t[c+2] ^ t[c+3], f = t[c];
            t[c]   ^= x ^ xt(t[c]   ^ t[c+1]); t[c+1] ^= x ^ xt(t[c+1] ^ t[c+2]);
            t[c+2] ^= x ^ xt(t[c+2] ^ t[c+3]); t[c+3] ^= x ^ xt(t[c+3] ^ f);
        }
        for (int i = 0; i < 16; i++) s[i] = t[i] ^ a.rk[16 * r + i];
    }
    memcpy(out, s, 16);
}

static void aesDec(const Aes &a, const uint8_t in[16], uint8_t out[16]) {
    uint8_t s[16], t[16];
    for (int i = 0; i < 16; i++) s[i] = in[i] ^ a.rk[160 + i];
    for (int r = 9; r >= 0; r--) {
        for (int i = 0; i < 16; i++) t[(i + 4 * (i % 4)) % 16] = a.inv[s[i]];
        for (int i = 0; i < 16; i++) t[i] ^= a.rk[16 * r + i];
        if (r) for (int c = 0; c < 16; c += 4) {
            uint8_t v[4]; memcpy(v, t + c, 4);
            for (int i = 0; i < 4; i++)
                t[c+i] = gmul(v[i], 14) ^ gmul(v[(i+1)%4], 11) ^ gmul(v[(i+2)%4], 13) ^ gmul(v[(i+3)%4], 9);
        }
        memcpy(s, t, 16);
    }
    memcpy(out, s, 16);
}

// CCM with 13-byte nonce and 8-byte tag. Works in place. Returns false on a bad tag.
static bool ccm(const Aes &a, bool enc, const uint8_t nonce[13], const uint8_t *aad, int alen,
                uint8_t *data, int len, uint8_t tag[8]) {
    uint8_t x[16], b[16] = {}, s[16], ctr[16] = {};
    b[0] = 0x59; memcpy(b + 1, nonce, 13); b[14] = len >> 8; b[15] = len & 0xff;
    aesEnc(a, b, x);
    uint8_t h[48] = {}; h[0] = alen >> 8; h[1] = alen & 0xff; memcpy(h + 2, aad, alen);
    for (int o = 0; o < alen + 2; o += 16) { for (int i = 0; i < 16; i++) x[i] ^= h[o + i]; aesEnc(a, x, x); }
    ctr[0] = 1; memcpy(ctr + 1, nonce, 13);
    for (int o = 0, n = 1; o < len; o += 16, n++) {
        ctr[14] = n >> 8; ctr[15] = n & 0xff; aesEnc(a, ctr, s);
        int m = len - o < 16 ? len - o : 16;
        for (int i = 0; i < m; i++) {
            uint8_t plain = enc ? data[o + i] : data[o + i] ^ s[i];
            data[o + i] ^= s[i];
            x[i] ^= plain;
        }
        aesEnc(a, x, x);
    }
    ctr[14] = ctr[15] = 0; aesEnc(a, ctr, s);
    uint8_t diff = 0;
    for (int i = 0; i < 8; i++) {
        uint8_t t = x[i] ^ s[i];
        if (enc) tag[i] = t; else diff |= t ^ tag[i];
    }
    return diff == 0;
}

// RFC 3394. n = number of 8-byte blocks of plaintext.
static bool keyUnwrap(const uint8_t kek[16], const uint8_t *in, int n, uint8_t *out) {
    Aes a; aesInit(a, kek);
    uint8_t A[8], b[16]; memcpy(A, in, 8); memcpy(out, in + 8, 8 * n);
    for (int j = 5; j >= 0; j--)
        for (int i = n; i >= 1; i--) {
            memcpy(b, A, 8); b[7] ^= (uint8_t)(n * j + i); memcpy(b + 8, out + 8 * (i - 1), 8);
            aesDec(a, b, b); memcpy(A, b, 8); memcpy(out + 8 * (i - 1), b + 8, 8);
        }
    for (int i = 0; i < 8; i++) if (A[i] != 0xa6) return false;
    return true;
}
