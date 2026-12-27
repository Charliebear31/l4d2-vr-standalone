/* Small DLLs the game and the mod import, answered the way an offline headset would:
 *  WINHTTP / WININET: the mod's update check and Valve's web calls fail as "no connection";
 *  BCRYPT: random bytes and SHA-256 (other hash algorithms report "not found");
 *  RPCRT4: UUIDs; OLEAUT32 (by ordinal): BSTRs and VARIANT init/clear;
 *  SETUPAPI: no devices; IPHLPAPI: no adapters; AVIFIL32: the engine's AVI recorder is off;
 *  WS2_32 additions to shims_net.c (getsockopt, WSASetLastError, inet_pton, WSASendTo). */
#include "host.h"
#include <stdlib.h>
#include <time.h>

#define S(dll, name) static void shim_##dll##_##name(Cpu *c)
#define E(dll, name) { #dll, #name, shim_##dll##_##name }

static uint32_t g_last_error_set(uint32_t e);   /* SetLastError through the kernel shim */
static void rand_bytes(uint8_t *p, size_t n) {
    static uint64_t s;
    if (!s) s = (uint64_t)time(0) ^ ((uint64_t)(uintptr_t)&s << 16) ^ 0x9E3779B97F4A7C15ull;
    for (size_t i = 0; i < n; i++) { s ^= s << 13; s ^= s >> 7; s ^= s << 17; p[i] = (uint8_t)(s >> 24); }
}

/* ---------------------------------------------------------------- WINHTTP (stdcall) */
#define ERROR_WINHTTP_CANNOT_CONNECT 12029u
#define ERROR_INTERNET_CANNOT_CONNECT 12029u
S(WINHTTP, WinHttpOpen) { RET_STD(5, 0x7000); }                       /* a session handle; connections fail */
S(WINHTTP, WinHttpConnect) { RET_STD(4, 0x7001); }
S(WINHTTP, WinHttpOpenRequest) { RET_STD(7, 0x7002); }
S(WINHTTP, WinHttpSetTimeouts) { RET_STD(5, 1); }
S(WINHTTP, WinHttpSendRequest) { g_last_error_set(ERROR_WINHTTP_CANNOT_CONNECT); RET_STD(7, 0); }
S(WINHTTP, WinHttpReceiveResponse) { g_last_error_set(ERROR_WINHTTP_CANNOT_CONNECT); RET_STD(2, 0); }
S(WINHTTP, WinHttpQueryHeaders) { g_last_error_set(ERROR_WINHTTP_CANNOT_CONNECT); RET_STD(6, 0); }
S(WINHTTP, WinHttpQueryDataAvailable) { if (ARG(1)) M4(ARG(1)) = 0; g_last_error_set(ERROR_WINHTTP_CANNOT_CONNECT); RET_STD(2, 0); }
S(WINHTTP, WinHttpReadData) { if (ARG(3)) M4(ARG(3)) = 0; g_last_error_set(ERROR_WINHTTP_CANNOT_CONNECT); RET_STD(4, 0); }
S(WINHTTP, WinHttpCloseHandle) { RET_STD(1, 1); }
S(WINHTTP, WinHttpCrackUrl) { g_last_error_set(87); RET_STD(4, 0); }   /* nothing to crack for: callers bail out */

/* ---------------------------------------------------------------- WININET (stdcall) */
S(WININET, InternetOpenA) { RET_STD(5, 0x7100); }
S(WININET, InternetOpenUrlA) { g_last_error_set(ERROR_INTERNET_CANNOT_CONNECT); RET_STD(6, 0); }
S(WININET, InternetReadFile) { if (ARG(3)) M4(ARG(3)) = 0; RET_STD(4, 0); }
S(WININET, HttpQueryInfoA) { g_last_error_set(ERROR_INTERNET_CANNOT_CONNECT); RET_STD(5, 0); }
S(WININET, InternetSetStatusCallback) { RET_STD(2, 0); }
S(WININET, InternetCrackUrlA) { g_last_error_set(87); RET_STD(4, 0); }
S(WININET, InternetCloseHandle) { RET_STD(1, 1); }

/* ---------------------------------------------------------------- BCRYPT (stdcall, NTSTATUS) */
#define ST_OK 0u
#define ST_NOT_FOUND 0xC0000225u
#define ST_INVALID 0xC000000Du
#define ST_SMALL 0xC0000023u
typedef struct { uint32_t h[8]; uint8_t buf[64]; uint64_t len; } Sha;
static const uint32_t K[64] = {
    0x428a2f98,0x71374491,0xb5c0fbcf,0xe9b5dba5,0x3956c25b,0x59f111f1,0x923f82a4,0xab1c5ed5,0xd807aa98,0x12835b01,0x243185be,0x550c7dc3,
    0x72be5d74,0x80deb1fe,0x9bdc06a7,0xc19bf174,0xe49b69c1,0xefbe4786,0x0fc19dc6,0x240ca1cc,0x2de92c6f,0x4a7484aa,0x5cb0a9dc,0x76f988da,
    0x983e5152,0xa831c66d,0xb00327c8,0xbf597fc7,0xc6e00bf3,0xd5a79147,0x06ca6351,0x14292967,0x27b70a85,0x2e1b2138,0x4d2c6dfc,0x53380d13,
    0x650a7354,0x766a0abb,0x81c2c92e,0x92722c85,0xa2bfe8a1,0xa81a664b,0xc24b8b70,0xc76c51a3,0xd192e819,0xd6990624,0xf40e3585,0x106aa070,
    0x19a4c116,0x1e376c08,0x2748774c,0x34b0bcb5,0x391c0cb3,0x4ed8aa4a,0x5b9cca4f,0x682e6ff3,0x748f82ee,0x78a5636f,0x84c87814,0x8cc70208,
    0x90befffa,0xa4506ceb,0xbef9a3f7,0xc67178f2 };
#define ROR(x, n) ((x) >> (n) | (x) << (32 - (n)))
static void sha_block(uint32_t h[8], const uint8_t *p) {
    uint32_t w[64], a, b, cc, d, e, f, g, hh;
    for (int i = 0; i < 16; i++) w[i] = (uint32_t)p[4 * i] << 24 | (uint32_t)p[4 * i + 1] << 16 | (uint32_t)p[4 * i + 2] << 8 | p[4 * i + 3];
    for (int i = 16; i < 64; i++) {
        uint32_t s0 = ROR(w[i - 15], 7) ^ ROR(w[i - 15], 18) ^ (w[i - 15] >> 3), s1 = ROR(w[i - 2], 17) ^ ROR(w[i - 2], 19) ^ (w[i - 2] >> 10);
        w[i] = w[i - 16] + s0 + w[i - 7] + s1;
    }
    a = h[0]; b = h[1]; cc = h[2]; d = h[3]; e = h[4]; f = h[5]; g = h[6]; hh = h[7];
    for (int i = 0; i < 64; i++) {
        uint32_t t1 = hh + (ROR(e, 6) ^ ROR(e, 11) ^ ROR(e, 25)) + ((e & f) ^ (~e & g)) + K[i] + w[i];
        uint32_t t2 = (ROR(a, 2) ^ ROR(a, 13) ^ ROR(a, 22)) + ((a & b) ^ (a & cc) ^ (b & cc));
        hh = g; g = f; f = e; e = d + t1; d = cc; cc = b; b = a; a = t1 + t2;
    }
    h[0] += a; h[1] += b; h[2] += cc; h[3] += d; h[4] += e; h[5] += f; h[6] += g; h[7] += hh;
}
static void sha_init(Sha *s) {
    static const uint32_t iv[8] = { 0x6a09e667,0xbb67ae85,0x3c6ef372,0xa54ff53a,0x510e527f,0x9b05688c,0x1f83d9ab,0x5be0cd19 };
    memcpy(s->h, iv, 32); s->len = 0;
}
static void sha_add(Sha *s, const uint8_t *p, size_t n) {
    while (n--) { s->buf[s->len++ % 64] = *p++; if (s->len % 64 == 0) sha_block(s->h, s->buf); }
}
static void sha_done(Sha *s, uint8_t out[32]) {
    uint64_t bits = s->len * 8; uint8_t pad = 0x80, z = 0;
    sha_add(s, &pad, 1);
    while (s->len % 64 != 56) sha_add(s, &z, 1);
    for (int i = 7; i >= 0; i--) { uint8_t b = (uint8_t)(bits >> (8 * i)); sha_add(s, &b, 1); }
    for (int i = 0; i < 8; i++) { out[4 * i] = (uint8_t)(s->h[i] >> 24); out[4 * i + 1] = (uint8_t)(s->h[i] >> 16); out[4 * i + 2] = (uint8_t)(s->h[i] >> 8); out[4 * i + 3] = (uint8_t)s->h[i]; }
}
static int wide_eq(uint32_t g, const char *a) {   /* guest UTF-16 string == ASCII a (case-insensitive) */
    if (!g) return 0;
    for (;; g += 2, a++) {
        uint16_t ch = M2(g); char x = *a;
        if ((ch | 32) != (uint16_t)(x | 32) && !(ch == 0 && x == 0)) return 0;
        if (!ch) return 1;
    }
}
#define ALG_RNG 0xB0000001u
#define ALG_SHA256 0xB0000002u
S(BCRYPT, BCryptOpenAlgorithmProvider) {   /* (*hAlg, algId, impl, flags) */
    uint32_t id = ARG(1), h = 0;
    if (wide_eq(id, "RNG")) h = ALG_RNG; else if (wide_eq(id, "SHA256")) h = ALG_SHA256;
    if (!h) RET_STD(4, ST_NOT_FOUND);
    if (ARG(0)) M4(ARG(0)) = h;
    RET_STD(4, ST_OK);
}
S(BCRYPT, BCryptCloseAlgorithmProvider) { RET_STD(2, ST_OK); }
S(BCRYPT, BCryptGenRandom) {   /* (hAlg, buf, len, flags) */
    if (ARG(1) && ARG(2)) rand_bytes(GP(ARG(1)), ARG(2));
    RET_STD(4, ST_OK);
}
S(BCRYPT, BCryptGetProperty) {   /* (h, prop, out, cb, *result, flags): ObjectLength / HashDigestLength */
    uint32_t prop = ARG(1), out = ARG(2), cb = ARG(3), v;
    if (wide_eq(prop, "ObjectLength")) v = sizeof(Sha);
    else if (wide_eq(prop, "HashDigestLength")) v = 32;
    else if (wide_eq(prop, "HashBlockLength")) v = 64;
    else RET_STD(6, ST_NOT_FOUND);
    if (ARG(4)) M4(ARG(4)) = 4;
    if (cb < 4) RET_STD(6, ST_SMALL);
    if (out) M4(out) = v;
    RET_STD(6, ST_OK);
}
/* hash objects live in host memory; the handle is an index */
static Sha *hashes[256];
S(BCRYPT, BCryptCreateHash) {   /* (hAlg, *hHash, obj, cbObj, secret, cbSecret, flags) */
    if (ARG(0) != ALG_SHA256 || ARG(5)) RET_STD(7, ST_INVALID);   /* no HMAC */
    for (uint32_t i = 1; i < 256; i++) if (!hashes[i]) {
        hashes[i] = calloc(1, sizeof(Sha)); sha_init(hashes[i]);
        if (ARG(1)) M4(ARG(1)) = 0xB1000000u | i;
        RET_STD(7, ST_OK);
    }
    RET_STD(7, ST_INVALID);
}
static Sha *hash_of(uint32_t h) { return (h & 0xffffff00u) == 0xB1000000u && hashes[h & 0xff] ? hashes[h & 0xff] : 0; }
S(BCRYPT, BCryptHashData) {   /* (h, in, cb, flags) */
    Sha *s = hash_of(ARG(0)); if (!s) RET_STD(4, ST_INVALID);
    if (ARG(2)) sha_add(s, GP(ARG(1)), ARG(2));
    RET_STD(4, ST_OK);
}
S(BCRYPT, BCryptFinishHash) {   /* (h, out, cb, flags) */
    Sha *s = hash_of(ARG(0)); if (!s || ARG(2) != 32) RET_STD(4, ST_INVALID);
    uint8_t d[32]; sha_done(s, d); memcpy(GP(ARG(1)), d, 32);
    RET_STD(4, ST_OK);
}
S(BCRYPT, BCryptDestroyHash) {
    Sha *s = hash_of(ARG(0)); if (s) { free(s); hashes[ARG(0) & 0xff] = 0; }
    RET_STD(1, ST_OK);
}

/* ---------------------------------------------------------------- RPCRT4 */
static int hexv(int ch) { return ch >= '0' && ch <= '9' ? ch - '0' : (ch | 32) >= 'a' && (ch | 32) <= 'f' ? (ch | 32) - 'a' + 10 : -1; }
S(RPCRT4, UuidCreate) {
    uint8_t u[16]; rand_bytes(u, 16); u[7] = (u[7] & 0x0f) | 0x40; u[8] = (u[8] & 0x3f) | 0x80;
    memcpy(GP(ARG(0)), u, 16); RET_STD(1, 0);
}
S(RPCRT4, UuidEqual) {   /* (u1*, u2*, *status) */
    if (ARG(2)) M4(ARG(2)) = 0;
    RET_STD(3, memcmp(GP(ARG(0)), GP(ARG(1)), 16) == 0);
}
S(RPCRT4, UuidToStringA) {   /* (uuid*, char **out) */
    const uint8_t *u = GP(ARG(0)); uint32_t d1; uint16_t d2, d3; memcpy(&d1, u, 4); memcpy(&d2, u + 4, 2); memcpy(&d3, u + 6, 2);
    char s[40];
    snprintf(s, sizeof s, "%08x-%04x-%04x-%02x%02x-%02x%02x%02x%02x%02x%02x", d1, d2, d3, u[8], u[9], u[10], u[11], u[12], u[13], u[14], u[15]);
    M4(ARG(1)) = g_strdup(s); RET_STD(2, 0);
}
S(RPCRT4, UuidFromStringA) {   /* (char *s, uuid*) */
    const char *s = GP(ARG(0)); uint8_t u[16]; int n = 0, hi = -1;
    for (; *s && n < 16; s++) { if (*s == '-' || *s == '{' || *s == '}') continue; int v = hexv(*s); if (v < 0) RET_STD(2, 1705); if (hi < 0) hi = v; else { u[n++] = (uint8_t)(hi << 4 | v); hi = -1; } }
    if (n != 16) RET_STD(2, 1705);   /* RPC_S_INVALID_STRING_UUID */
    /* first three fields are little-endian in memory */
    uint8_t o[16] = { u[3], u[2], u[1], u[0], u[5], u[4], u[7], u[6] }; memcpy(o + 8, u + 8, 8);
    memcpy(GP(ARG(1)), o, 16); RET_STD(2, 0);
}
S(RPCRT4, RpcStringFreeA) { if (ARG(0) && M4(ARG(0))) { g_free(M4(ARG(0))); M4(ARG(0)) = 0; } RET_STD(1, 0); }

/* ---------------------------------------------------------------- OLEAUT32 (ordinals) */
S(OLEAUT32, ordinal_2) {   /* SysAllocString(wchar *) -> BSTR (length prefix before the text) */
    uint32_t s = ARG(0); if (!s) RET_STD(1, 0);
    uint32_t n = 0; while (M2(s + 2 * n)) n++;
    uint32_t b = g_malloc(4 + 2 * n + 2); M4(b) = 2 * n; memcpy(GP(b + 4), GP(s), 2 * n); M2(b + 4 + 2 * n) = 0;
    RET_STD(1, b + 4);
}
S(OLEAUT32, ordinal_6) { if (ARG(0)) g_free(ARG(0) - 4); RET_STD(1, 0); }    /* SysFreeString */
S(OLEAUT32, ordinal_8) { if (ARG(0)) memset(GP(ARG(0)), 0, 16); RET_STD(1, 0); }   /* VariantInit */
S(OLEAUT32, ordinal_9) {   /* VariantClear: frees a BSTR (VT_BSTR 8) */
    uint32_t v = ARG(0);
    if (v) { if (M2(v) == 8 && M4(v + 8)) g_free(M4(v + 8) - 4); memset(GP(v), 0, 16); }
    RET_STD(1, 0);
}

/* ---------------------------------------------------------------- SETUPAPI, IPHLPAPI */
S(SETUPAPI, SetupDiGetClassDevsW) { g_last_error_set(259); RET_STD(4, 0xFFFFFFFFu); }   /* INVALID_HANDLE_VALUE */
S(SETUPAPI, SetupDiEnumDeviceInterfaces) { g_last_error_set(259); RET_STD(5, 0); }        /* ERROR_NO_MORE_ITEMS */
S(SETUPAPI, SetupDiGetDeviceInterfaceDetailW) { g_last_error_set(259); RET_STD(6, 0); }
S(SETUPAPI, SetupDiOpenDevRegKey) { RET_STD(6, 0xFFFFFFFFu); }
S(IPHLPAPI, GetAdaptersInfo) { if (ARG(1)) M4(ARG(1)) = 0; RET_STD(2, 232); }   /* ERROR_NO_DATA */

/* ---------------------------------------------------------------- AVIFIL32: recorder off */
#define AVIERR_FILEOPEN 0x80044067u
S(AVIFIL32, AVIFileInit) { RET_STD(0, 0); }
S(AVIFIL32, AVIFileExit) { RET_STD(0, 0); }
S(AVIFIL32, AVIFileOpenA) { if (ARG(0)) M4(ARG(0)) = 0; RET_STD(4, AVIERR_FILEOPEN); }
S(AVIFIL32, AVIFileRelease) { RET_STD(1, 0); }
S(AVIFIL32, AVIFileInfoA) { RET_STD(3, AVIERR_FILEOPEN); }
S(AVIFIL32, AVIFileGetStream) { if (ARG(1)) M4(ARG(1)) = 0; RET_STD(4, AVIERR_FILEOPEN); }
S(AVIFIL32, AVIFileCreateStreamA) { if (ARG(1)) M4(ARG(1)) = 0; RET_STD(3, AVIERR_FILEOPEN); }
S(AVIFIL32, AVIMakeCompressedStream) { if (ARG(0)) M4(ARG(0)) = 0; RET_STD(4, AVIERR_FILEOPEN); }
S(AVIFIL32, AVISaveOptions) { RET_STD(5, 0); }
S(AVIFIL32, AVIStreamRelease) { RET_STD(1, 0); }
S(AVIFIL32, AVIStreamSetFormat) { RET_STD(4, AVIERR_FILEOPEN); }
S(AVIFIL32, AVIStreamWrite) { RET_STD(8, AVIERR_FILEOPEN); }
S(AVIFIL32, AVIStreamStart) { RET_STD(1, 0); }
S(AVIFIL32, AVIStreamLength) { RET_STD(1, 0); }
S(AVIFIL32, AVIStreamGetFrameOpen) { RET_STD(2, 0); }
S(AVIFIL32, AVIStreamGetFrame) { RET_STD(2, 0); }
S(AVIFIL32, AVIStreamGetFrameClose) { RET_STD(1, 0); }

/* ---------------------------------------------------------------- WS2_32 additions */
extern uint32_t g_wsa_err;              /* shims_net.c (WSAGetLastError reads it) */
S(WS2_32, ordinal_7) {                  /* getsockopt(s, level, name, val, lenp): buffer sizes etc. */
    if (ARG(3) && ARG(4) && M4(ARG(4)) >= 4) { M4(ARG(3)) = ARG(2) == 0x1002 || ARG(2) == 0x1001 ? 65536 : 0; M4(ARG(4)) = 4; }
    RET_STD(5, 0);
}
S(WS2_32, ordinal_112) { g_wsa_err = ARG(0); RET_STD(1, 0); }           /* WSASetLastError */
S(WS2_32, inet_pton) {   /* (af, src, dst): IPv4 only */
    if (ARG(0) != 2) RET_STD(3, 0);
    unsigned a, b, cc, d; char tail;
    if (sscanf(GP(ARG(1)), "%u.%u.%u.%u%c", &a, &b, &cc, &d, &tail) != 4 || a > 255 || b > 255 || cc > 255 || d > 255) RET_STD(3, 0);
    uint8_t *o = GP(ARG(2)); o[0] = (uint8_t)a; o[1] = (uint8_t)b; o[2] = (uint8_t)cc; o[3] = (uint8_t)d;
    RET_STD(3, 1);
}

/* the thread's GetLastError slot (shims_win_common.h) */
static uint32_t g_last_error_set(uint32_t e) {
    extern uint32_t *win_last_error_ptr(void);
    *win_last_error_ptr() = e;
    return e;
}

const ShimEnt shims_extra[] = {
    E(WINHTTP, WinHttpOpen), E(WINHTTP, WinHttpConnect), E(WINHTTP, WinHttpOpenRequest), E(WINHTTP, WinHttpSetTimeouts),
    E(WINHTTP, WinHttpSendRequest), E(WINHTTP, WinHttpReceiveResponse), E(WINHTTP, WinHttpQueryHeaders),
    E(WINHTTP, WinHttpQueryDataAvailable), E(WINHTTP, WinHttpReadData), E(WINHTTP, WinHttpCloseHandle), E(WINHTTP, WinHttpCrackUrl),
    E(WININET, InternetOpenA), E(WININET, InternetOpenUrlA), E(WININET, InternetReadFile), E(WININET, HttpQueryInfoA),
    E(WININET, InternetSetStatusCallback), E(WININET, InternetCrackUrlA), E(WININET, InternetCloseHandle),
    E(BCRYPT, BCryptOpenAlgorithmProvider), E(BCRYPT, BCryptCloseAlgorithmProvider), E(BCRYPT, BCryptGenRandom),
    E(BCRYPT, BCryptGetProperty), E(BCRYPT, BCryptCreateHash), E(BCRYPT, BCryptHashData), E(BCRYPT, BCryptFinishHash),
    E(BCRYPT, BCryptDestroyHash),
    E(RPCRT4, UuidCreate), E(RPCRT4, UuidEqual), E(RPCRT4, UuidToStringA), E(RPCRT4, UuidFromStringA), E(RPCRT4, RpcStringFreeA),
    E(OLEAUT32, ordinal_2), E(OLEAUT32, ordinal_6), E(OLEAUT32, ordinal_8), E(OLEAUT32, ordinal_9),
    E(SETUPAPI, SetupDiGetClassDevsW), E(SETUPAPI, SetupDiEnumDeviceInterfaces), E(SETUPAPI, SetupDiGetDeviceInterfaceDetailW),
    E(SETUPAPI, SetupDiOpenDevRegKey), E(IPHLPAPI, GetAdaptersInfo),
    E(AVIFIL32, AVIFileInit), E(AVIFIL32, AVIFileExit), E(AVIFIL32, AVIFileOpenA), E(AVIFIL32, AVIFileRelease),
    E(AVIFIL32, AVIFileInfoA), E(AVIFIL32, AVIFileGetStream), E(AVIFIL32, AVIFileCreateStreamA), E(AVIFIL32, AVIMakeCompressedStream),
    E(AVIFIL32, AVISaveOptions), E(AVIFIL32, AVIStreamRelease), E(AVIFIL32, AVIStreamSetFormat), E(AVIFIL32, AVIStreamWrite),
    E(AVIFIL32, AVIStreamStart), E(AVIFIL32, AVIStreamLength), E(AVIFIL32, AVIStreamGetFrameOpen), E(AVIFIL32, AVIStreamGetFrame),
    E(AVIFIL32, AVIStreamGetFrameClose),
    E(WS2_32, ordinal_7), E(WS2_32, ordinal_112), E(WS2_32, inet_pton),
    { 0, 0, 0 }
};
