// SPDX-License-Identifier: ISC
//
// xahaud's interface to pqov (UOV, OV(256,119,45), compressed public key).
//
// This is the only file in external/pqov that is not upstream code. It is
// compiled once per SIMD variant; PQOV_SHIM_VARIANT (portable, avx2) gives
// each build its own symbol prefix, so one binary can hold all of them and
// choose at run time (see src/libxrpl/protocol/PQPublicKey.cpp). pqov itself
// namespaces every external symbol by implementation, so the variants do not
// collide.
//
// Every function returns 0 on success and -1 on failure.

#include <stddef.h>
#include <stdint.h>
#include <stdlib.h>
#include <string.h>

#include <openssl/crypto.h>
#include <openssl/rand.h>

#include "ov.h"
#include "ov_keypair.h"
#include "params.h"
#include "utils_randombytes.h"

#if !defined(_OV256_119_45) || !defined(_OV_PKC)
#error "pqov_shim.c is written for OV(256,119,45) with compressed public keys"
#endif

#ifndef PQOV_SHIM_VARIANT
#error "PQOV_SHIM_VARIANT must name the variant (portable, avx2)"
#endif

#define PQOV_SHIM_CAT_(a, b, c) a##b##_##c
#define PQOV_SHIM_CAT(a, b, c) PQOV_SHIM_CAT_(a, b, c)
#define PQOV_SHIM(name) PQOV_SHIM_CAT(pqov_, PQOV_SHIM_VARIANT, name)

// The sizes the C++ side hard-codes. A parameter change must fail the build
// here, not corrupt memory there.
_Static_assert(sizeof(cpk_t) == 46591, "compressed public key size");
_Static_assert(sizeof(pk_t) == 321300, "expanded public key size");
_Static_assert(OV_SIGNATUREBYTES == 135, "signature size");
_Static_assert(LEN_SKSEED == 32, "secret seed size");

// pqov draws the per-signature salt from randombytes(). Upstream's OpenSSL
// wrapper ignores the result of RAND_bytes(), which would sign with an
// uninitialised salt if the generator ever failed. randombytes() cannot
// report a failure and ov_sign() does not ask, so this one records it: the
// buffer is zeroed, so that nothing indeterminate is used, and
// sign_from_seed() below discards the signature and fails. Only signing
// draws random bytes; signing happens in an RPC handler, and a generator
// that fails there is not a reason to stop the server.
static _Thread_local int shim_random_failed = 0;

void
randombytes(unsigned char* x, unsigned long long xlen)
{
    while (xlen > 0)
    {
        int const n = xlen > 0x40000000ULL ? 0x40000000 : (int)xlen;
        if (RAND_bytes(x, n) != 1)
        {
            shim_random_failed = 1;
            memset(x, 0, (size_t)xlen);
            return;
        }
        x += n;
        xlen -= (unsigned long long)n;
    }
}

static sk_t*
shim_alloc_sk(void)
{
    return (sk_t*)malloc(sizeof(sk_t));
}

static void
shim_free_sk(sk_t* sk)
{
    if (sk)
    {
        OPENSSL_cleanse(sk, sizeof(sk_t));
        free(sk);
    }
}

/// Verify with a compressed public key (expands it first).
int
PQOV_SHIM(verify_cpk)(
    const uint8_t* msg,
    size_t mlen,
    const uint8_t* sig,
    const uint8_t* cpk)
{
    return ov_expand_and_verify(msg, mlen, sig, (const cpk_t*)cpk) == 0 ? 0
                                                                        : -1;
}

/// Expand a compressed public key (46,591 bytes) to the form ov_verify uses
/// (321,300 bytes).
int
PQOV_SHIM(expand_public_key)(uint8_t* pk, const uint8_t* cpk)
{
    return expand_pk((pk_t*)pk, (const cpk_t*)cpk) == 0 ? 0 : -1;
}

/// Verify with an already expanded public key.
int
PQOV_SHIM(verify_pk)(
    const uint8_t* msg,
    size_t mlen,
    const uint8_t* sig,
    const uint8_t* pk)
{
    return ov_verify(msg, mlen, sig, (const pk_t*)pk) == 0 ? 0 : -1;
}

/// Derive the compressed public key from a 32 byte secret seed.
int
PQOV_SHIM(keypair_from_seed)(uint8_t* cpk, const uint8_t* seed)
{
    sk_t* sk = shim_alloc_sk();
    if (!sk)
        return -1;
    int const r = generate_keypair_pkc((cpk_t*)cpk, sk, seed);
    shim_free_sk(sk);
    return r == 0 ? 0 : -1;
}

/// Sign with a 32 byte secret seed. The signature is salted, so two
/// signatures of one message differ.
int
PQOV_SHIM(sign_from_seed)(
    uint8_t* sig,
    const uint8_t* seed,
    const uint8_t* msg,
    size_t mlen)
{
    sk_t* sk = shim_alloc_sk();
    if (!sk)
        return -1;
    shim_random_failed = 0;
    int r = expand_sk(sk, seed);
    if (r == 0)
        r = ov_sign(sig, sk, msg, mlen);
    shim_free_sk(sk);
    if (shim_random_failed)
    {
        // Made with a salt that was not random. Nobody gets to see it.
        shim_random_failed = 0;
        OPENSSL_cleanse(sig, OV_SIGNATUREBYTES);
        r = -1;
    }
    return r == 0 ? 0 : -1;
}
