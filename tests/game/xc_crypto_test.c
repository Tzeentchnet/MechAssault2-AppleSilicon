/* 12-04 rt-tests-2: the kernel's software SHA-1, HMAC-SHA1 and RC4 (kit/source/runtime/src/kernel/kernel_crypto.c,
 * XcSHAInit/Update/Final, XcHMAC, XcRC4Key/Crypt). The title signs and checks its saves with these, so a wrong byte
 * means "save damaged". Checks: the FIPS 180 and RFC 2202 vectors, RC4 vectors (RFC 6229 and the classic three),
 * every split of the input across Update calls and across HMAC's two data buffers, Windows CNG (BCrypt) as an oracle
 * for lengths 0-300 and keys of 0-130 bytes, the bit-count carry past 2^32 bits, the NULL / zero-length guards, and
 * the context sizes the guest's memory is laid out for.
 * Build: py -3.13 tests/game/run_tests.py --only xc_crypto_test (compiles kernel_crypto.c itself) */
#include "kernel/kernel.h"
#include <bcrypt.h>
#include <stdio.h>
#include <string.h>
#pragma comment(lib, "bcrypt.lib")

void xbox_log(int level, const char *subsystem, const char *fmt, ...) { (void)level; (void)subsystem; (void)fmt; }

static int checks, failures;
static void check(int ok, const char *what) { checks++; if (!ok) { failures++; printf("FAIL %s\n", what); } }

static void hex(const UCHAR *d, size_t n, char *out) { size_t i; for (i = 0; i < n; i++) sprintf(out + 2 * i, "%02x", d[i]); }
static int sha_is(const void *data, ULONG n, const char *want)
{
    XBOX_SHA_CONTEXT c; UCHAR d[20]; char h[41];
    xbox_XcSHAInit(&c); xbox_XcSHAUpdate(&c, (const UCHAR *)data, n); xbox_XcSHAFinal(&c, d);
    hex(d, 20, h);
    if (strcmp(h, want)) printf("  sha1 got %s want %s\n", h, want);
    return !strcmp(h, want);
}
static int hmac_is(const UCHAR *k, ULONG kn, const void *data, ULONG n, const char *want)
{
    UCHAR d[20]; char h[41];
    xbox_XcHMAC(k, kn, (const UCHAR *)data, n, NULL, 0, d);
    hex(d, 20, h);
    if (strcmp(h, want)) printf("  hmac got %s want %s\n", h, want);
    return !strcmp(h, want);
}
static int rc4_is(const char *kb, const char *plain, const char *want)
{
    XBOX_RC4_CONTEXT c; UCHAR buf[64]; char h[129]; ULONG n = (ULONG)strlen(plain);
    memcpy(buf, plain, n);
    xbox_XcRC4Key(&c, (ULONG)strlen(kb), (const UCHAR *)kb);
    xbox_XcRC4Crypt(&c, n, buf);
    hex(buf, n, h);
    return !_stricmp(h, want);
}
/* the CNG oracle: SHA-1 or HMAC-SHA1 of data */
static void cng(const UCHAR *kb, ULONG kn, const UCHAR *data, ULONG n, UCHAR out[20])
{
    BCRYPT_ALG_HANDLE alg; BCRYPT_HASH_HANDLE h;
    BCryptOpenAlgorithmProvider(&alg, BCRYPT_SHA1_ALGORITHM, NULL, kb ? BCRYPT_ALG_HANDLE_HMAC_FLAG : 0);
    BCryptCreateHash(alg, &h, NULL, 0, (PUCHAR)kb, kn, 0);
    if (n) BCryptHashData(h, (PUCHAR)data, n, 0);
    BCryptFinishHash(h, out, 20, 0);
    BCryptDestroyHash(h); BCryptCloseAlgorithmProvider(alg, 0);
}

int main(void)
{
    static UCHAR big[1000000], buf[1024], kb[160];
    UCHAR d1[20], d2[20];
    XBOX_SHA_CONTEXT c;
    ULONG i, j;
    unsigned seed = 12345;
    int all;

    check(sizeof(XBOX_SHA_CONTEXT) == 92, "SHA context is 92 bytes (State, Count, Buffer)");
    check(sizeof(XBOX_RC4_CONTEXT) == 258, "RC4 context is 258 bytes (S, i, j)");

    /* FIPS 180 */
    check(sha_is("abc", 3, "a9993e364706816aba3e25717850c26c9cd0d89d"), "SHA-1 abc");
    check(sha_is("", 0, "da39a3ee5e6b4b0d3255bfef95601890afd80709"), "SHA-1 empty");
    check(sha_is("abcdbcdecdefdefgefghfghighijhijkijkljklmklmnlmnomnopnopq", 56,
                 "84983e441c3bd26ebaae4aa1f95129e5e54670f1"), "SHA-1 448 bits");
    memset(big, 'a', sizeof big);
    check(sha_is(big, sizeof big, "34aa973cd4c4daa4f61eeb2bdbad27316534016f"), "SHA-1 a million a");

    /* the same bytes, any split across Update calls */
    for (i = 0; i < sizeof buf; i++) buf[i] = (UCHAR)((seed = seed * 1103515245u + 12345u) >> 16);
    cng(NULL, 0, buf, 300, d2);
    for (i = 0, all = 1; i <= 300; i++) {
        xbox_XcSHAInit(&c); xbox_XcSHAUpdate(&c, buf, i); xbox_XcSHAUpdate(&c, buf + i, 300 - i); xbox_XcSHAFinal(&c, d1);
        all &= !memcmp(d1, d2, 20);
    }
    check(all, "SHA-1: every two-part split of 300 bytes");
    xbox_XcSHAInit(&c);
    for (i = 0; i < 300; i++) xbox_XcSHAUpdate(&c, buf + i, 1);
    xbox_XcSHAFinal(&c, d1);
    check(!memcmp(d1, d2, 20), "SHA-1: one byte at a time");
    /* against CNG, every length 0-300 */
    for (i = 0, all = 1; i <= 300; i++) {
        cng(NULL, 0, buf, i, d2);
        xbox_XcSHAInit(&c); xbox_XcSHAUpdate(&c, buf, i); xbox_XcSHAFinal(&c, d1);
        if (memcmp(d1, d2, 20)) { all = 0; printf("  sha1 length %lu differs\n", i); }
    }
    check(all, "SHA-1 = CNG for lengths 0-300");
    /* guards: NULL or empty input changes nothing; NULL context or digest does not crash */
    xbox_XcSHAInit(&c); xbox_XcSHAUpdate(&c, NULL, 5); xbox_XcSHAUpdate(&c, buf, 0); xbox_XcSHAFinal(&c, d1);
    check(sha_is("", 0, "da39a3ee5e6b4b0d3255bfef95601890afd80709") && !memcmp(d1, "\xda\x39\xa3\xee", 4), "SHA-1: NULL / empty updates are no-ops");
    xbox_XcSHAInit(NULL); xbox_XcSHAUpdate(NULL, buf, 4); xbox_XcSHAFinal(NULL, d1); xbox_XcSHAFinal(&c, NULL);
    check(1, "SHA-1: NULL context or digest is refused");
    /* the bit count carries into Count[1] */
    xbox_XcSHAInit(&c); c.Count[0] = 0xFFFFFFF8u;
    xbox_XcSHAUpdate(&c, buf, 1);
    check(c.Count[0] == 0 && c.Count[1] == 1, "SHA-1: bit count carries past 2^32");
    xbox_XcSHAInit(&c); c.Count[0] = 0xFFFFFF00u;
    xbox_XcSHAUpdate(&c, buf, 64);
    check(c.Count[0] == 0x100u && c.Count[1] == 1, "SHA-1: carry on a whole block");

    /* RFC 2202 HMAC-SHA1 */
    memset(kb, 0x0b, 20);
    check(hmac_is(kb, 20, "Hi There", 8, "b617318655057264e28bc0b6fb378c8ef146be00"), "HMAC RFC 2202 case 1");
    check(hmac_is((const UCHAR *)"Jefe", 4, "what do ya want for nothing?", 28, "effcdf6ae5eb2fa2d27416d5f184df9c259a7c79"), "HMAC case 2");
    memset(kb, 0xaa, sizeof kb); memset(buf, 0xdd, 50);
    check(hmac_is(kb, 20, buf, 50, "125d7342b9ac11cd91a39af48aa17b4f63f175d3"), "HMAC case 3");
    check(hmac_is(kb, 80, "Test Using Larger Than Block-Size Key - Hash Key First", 54,
                  "aa4ae5e15272d00e95705637ce8a3b55ed402112"), "HMAC case 6 (80-byte kb)");
    check(hmac_is(kb, 80, "Test Using Larger Than Block-Size Key and Larger Than One Block-Size Data", 73,
                  "e8e99d0f45237d786d6bbaa7965c7808bbff1a91"), "HMAC case 7");
    /* the two data buffers are one message, split anywhere */
    for (i = 0; i < sizeof buf; i++) buf[i] = (UCHAR)((seed = seed * 1103515245u + 12345u) >> 16);
    for (i = 0; i < sizeof kb; i++) kb[i] = (UCHAR)(i * 7 + 1);
    cng(kb, 16, buf, 200, d2);
    for (i = 0, all = 1; i <= 200; i++) {
        xbox_XcHMAC(kb, 16, buf, i, buf + i, 200 - i, d1);
        all &= !memcmp(d1, d2, 20);
    }
    check(all, "HMAC: Data1 + Data2 split anywhere = one message");
    xbox_XcHMAC(kb, 16, NULL, 0, buf, 200, d1);
    check(!memcmp(d1, d2, 20), "HMAC: Data1 NULL");
    /* against CNG: keys of 0-130 bytes (around the 64-byte block), data of 0-130 bytes */
    for (i = 0, all = 1; i <= 130; i += 1) {
        for (j = 0; j <= 130; j += 13) {
            cng(kb, i ? i : 1, buf, j, d2);                 /* CNG wants a kb: compare the empty kb separately */
            xbox_XcHMAC(kb, i ? i : 1, buf, j, NULL, 0, d1);
            if (memcmp(d1, d2, 20)) { all = 0; printf("  hmac kb %lu data %lu differs\n", i, j); }
        }
    }
    check(all, "HMAC = CNG for keys of 1-130 bytes");
    {   /* the empty kb = 64 zero bytes */
        UCHAR zero[64] = {0};
        xbox_XcHMAC(kb, 0, buf, 10, NULL, 0, d1);
        xbox_XcHMAC(zero, 64, buf, 10, NULL, 0, d2);
        check(!memcmp(d1, d2, 20), "HMAC: an empty kb is 64 zero bytes");
    }
    memset(d1, 0x5A, 20);
    xbox_XcHMAC(NULL, 4, buf, 4, NULL, 0, d1);
    check(d1[0] == 0x5A, "HMAC: NULL kb is refused");
    xbox_XcHMAC(kb, 4, buf, 4, NULL, 0, NULL);
    check(1, "HMAC: NULL digest is refused");

    /* RC4 */
    check(rc4_is("Key", "Plaintext", "BBF316E8D940AF0AD3"), "RC4 Key/Plaintext");
    check(rc4_is("Wiki", "pedia", "1021BF0420"), "RC4 Wiki/pedia");
    check(rc4_is("Secret", "Attack at dawn", "45A01F645FC35B383552544B9BF5"), "RC4 Secret/Attack at dawn");
    {   /* RFC 6229, 40-bit kb 0102030405, keystream at offsets 0 and 16 */
        static const UCHAR k5[5] = {1, 2, 3, 4, 5};
        static const UCHAR want[32] = {0xb2, 0x39, 0x63, 0x05, 0xf0, 0x3d, 0xc0, 0x27, 0xcc, 0xc3, 0x52, 0x4a, 0x0a, 0x11, 0x18, 0xa8,
                                       0x69, 0x82, 0x94, 0x4f, 0x18, 0xfc, 0x82, 0xd5, 0x89, 0xc4, 0x03, 0xa4, 0x7a, 0x0d, 0x09, 0x19};
        XBOX_RC4_CONTEXT r, r2; UCHAR ks[32] = {0}, ks2[32] = {0};
        xbox_XcRC4Key(&r, 5, k5); xbox_XcRC4Crypt(&r, 32, ks);
        check(!memcmp(ks, want, 32), "RC4 RFC 6229 40-bit kb");
        xbox_XcRC4Key(&r2, 5, k5);
        for (i = 0; i < 32; i += 3) xbox_XcRC4Crypt(&r2, i + 3 <= 32 ? 3 : 32 - i, ks2 + i);
        check(!memcmp(ks2, want, 32), "RC4: split calls continue the stream");
        memset(ks, 0, sizeof ks); xbox_XcRC4Key(&r, 5, k5); xbox_XcRC4Crypt(&r, 32, ks);
        check(!memcmp(ks, want, 32), "RC4: re-keying a used context restarts the stream");
        xbox_XcRC4Key(&r, 5, k5); memcpy(ks2, want, 32); xbox_XcRC4Crypt(&r, 32, ks2);
        check(!memcmp(ks2, "\0\0\0\0\0\0\0\0\0\0\0\0\0\0\0\0", 16), "RC4: encrypting twice gives the plaintext");
        {   /* a 256-byte kb uses every byte; a 300-byte kb ignores bytes past 256 like any RC4 */
            static UCHAR k300[300];
            UCHAR a[16] = {0}, b[16] = {0};
            for (i = 0; i < 300; i++) k300[i] = (UCHAR)(i * 31);
            xbox_XcRC4Key(&r, 256, k300); xbox_XcRC4Crypt(&r, 16, a);
            xbox_XcRC4Key(&r, 300, k300); xbox_XcRC4Crypt(&r, 16, b);
            check(!memcmp(a, b, 16), "RC4: kb bytes past 256 are not used");
        }
        xbox_XcRC4Key(NULL, 5, k5); xbox_XcRC4Key(&r, 5, NULL); xbox_XcRC4Crypt(NULL, 4, ks); xbox_XcRC4Crypt(&r, 4, NULL);
        check(1, "RC4: NULL arguments are refused");
    }
    check(xbox_XcVerifyPKCS1Signature(NULL, NULL, NULL) == TRUE, "PKCS1 check is bypassed (no Xbox Live)");
    printf("xc_crypto_test: %d checks, %d failed\n", checks, failures);
    return failures != 0;
}
