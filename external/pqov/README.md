# pqov

UOV post-quantum signatures, parameter set OV(256,119,45) with compressed
public keys ("uov-Ip-pkc"), used by the `PQSignatures` amendment.

| | |
|:--|:--|
| Upstream | https://github.com/pqov/pqov |
| Commit | `7409e03` (2026-11-30) |
| Licence | CC0 or Apache-2.0 (upstream `LICENSE`, packaged under `licenses/`) |
| Here | `conanfile.py`, `conandata.yml`, `CMakeLists.txt`, `pqov_shim.c`, `test/pqov_selftest.c`, this file |

The upstream sources are not in this tree. `conanfile.py` downloads the
archive of the commit above, checks it against the SHA-256 in `conandata.yml`
and packages its `src/` and `utils/` unchanged. Nothing upstream is patched;
the build is steered with compile definitions only.

The recipe compiles nothing. `CMakeLists.txt` builds the packaged sources
together with `pqov_shim.c` as part of xahaud, so a change to the files in
this directory takes effect without exporting the recipe again. Export it
once per pinned commit:

```
conan export external/pqov --user xahaud --channel stable
```

## Why this commit

The round-3 parameters arrived in `f82ec0a` / `fac2ec1`. Three commits follow
them; two matter here:

- `3c67040`, `c97158c`: the portable (32/64-bit C) code is made branch-free
  again where compilers had turned a multiplication by a secret bit into a
  conditional jump, and `gf256v_squ_u64` gets a correctly sized accumulator.

The known-answer file for this parameter set is unchanged by them (see below).

## What is built

| Target | Sources | Notes |
|:--|:--|:--|
| `pqov_portable` | `src`, `src/ref`, `src/amd64` | plain C on 64-bit words; always built |
| `pqov_avx2` | the above plus `src/ssse3`, `src/avx2`, `utils/x86aesni` | x86-64 only; `-mavx2 -maes -mssse3` on these files alone |
| `pqov::pqov` | interface | links both; defines `PQOV_HAVE_AVX2`, `PQOV_HAVE_NEON` |

Both variants are compiled with `_OV256_119_45` and `_OV_PKC`. pqov puts every
external symbol in a per-implementation namespace
(`pqov_uov_Ip_pkc_amd64_*`, `pqov_uov_Ip_pkc_avx2_*`), and the dozen helper
symbols it leaves outside are renamed with compile definitions in
`CMakeLists.txt`, so the two libraries link into one binary without clashes.
The caller selects a variant at run time from the CPU's features.

NEON is not built. Architectures other than x86-64 get the portable variant.

Not compiled because nothing here needs them: the other parameter sets'
drivers, `src/neon`, `src/gfni`, `utils/fips202.*` (hashing goes through
OpenSSL's SHAKE256), `utils/utils_randombytes.c` (replaced, see below),
`sign.c` / `api.h` (the NIST API), benchmarks, unit tests and integrations.

## The shim

`pqov_shim.c` is compiled into each variant and exports, with the prefix
`pqov_portable_` or `pqov_avx2_`:

| Function | Purpose |
|:--|:--|
| `keypair_from_seed(cpk, seed)` | 32-byte secret seed -> 46,591-byte compressed public key |
| `sign_from_seed(sig, seed, msg, mlen)` | 135-byte salted signature |
| `verify_cpk(msg, mlen, sig, cpk)` | verify with a compressed key |
| `expand_public_key(pk, cpk)` | 46,591 -> 321,300 bytes |
| `verify_pk(msg, mlen, sig, pk)` | verify with an expanded key |

It also supplies `randombytes()`. Upstream's OpenSSL wrapper ignores the
result of `RAND_bytes()`; the one here records a failure, and
`sign_from_seed` then wipes the signature and returns an error, so a
signature made with a salt that was not random never leaves the shim, and a
failing generator does not stop the server. Secret keys expanded for signing
are wiped before they are freed.

Both variants are compiled with `-fno-strict-aliasing`: upstream reads byte
arrays through wider integer types wherever the pointers are aligned.

Key generation needs roughly 250 KB of stack and signing roughly 110 KB.
Verification and key expansion need under 20 KB.

## Self test

Configured on its own, this directory builds a self test. Point it at a
checkout of upstream at the commit above:

```
cmake -S external/pqov -B /tmp/pqov -DPQOV_UPSTREAM_DIR=<pqov checkout>
cmake --build /tmp/pqov && /tmp/pqov/pqov_selftest
```

The self test checks the first three vectors of the submitters' NIST
known-answer file for OV(256,119,45)-pkc, rejects tampered input, round-trips
its own signatures, and, where the CPU can run both variants, checks that
they derive identical keys and accept each other's signatures.

To check the whole known-answer file against upstream's published hash, in a
checkout of upstream at the commit above:

```
make CC=gcc PROJ=avx2  PARAM=3 VARIANT=2 KAT=1 PQCgenKAT_sign && ./PQCgenKAT_sign && sha256sum *.rsp
make clean
make CC=gcc PROJ=amd64 PARAM=3 VARIANT=2 KAT=1 PQCgenKAT_sign && ./PQCgenKAT_sign && sha256sum *.rsp
```

Both must print
`cf1de4ef6b4ec3476b36889b355423fa1dc01f18853d239fea5925028153f592`, the value
upstream lists in `SHA256SUMS` for `KAT/Ip-pkc`.

## Updating

Add the new commit's archive and SHA-256 to `conandata.yml` under a new
version, set that version in `conanfile.py` here and in the `requires` line
of the top-level `conanfile.py`, export, rebuild, and run the self test and
the two known-answer commands. A change of parameters or of key
format is a new `pq::KeyType` in xahaud, never an edit to this directory's
definitions.
