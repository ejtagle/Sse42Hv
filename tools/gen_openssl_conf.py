"""Generate openssl/include/openssl/configuration.h without running Perl.

EDK2's configure.py runs `perl Configure` (blocked here).  The only output the
build needs is this header, and the authoritative statement of which features
are compiled is the source list already baked into OpensslLib.inf.  So: for each
feature that Configure would normally disable, emit OPENSSL_NO_<X> only when the
corresponding sources are actually absent from the library.
"""
import pathlib
import re

ROOT = pathlib.Path(r"C:\Users\ejtagle\Documents\deepseek-harness\default-workspace\edkenv\edk2")
LIB = ROOT / "CryptoPkg" / "Library" / "OpensslLib"
INFS = [LIB / "OpensslLibFull.inf", LIB / "OpensslLibCrypto.inf"]
OUT = LIB / "openssl" / "include" / "openssl" / "configuration.h"

inf_text = ""
for p in INFS:
    if p.exists():
        inf_text += p.read_text(encoding="utf-8", errors="replace")
inf_l = inf_text.lower()

# feature name -> substrings whose presence in the .inf means "compiled in"
MARKERS = {
    "AFALGENG": ["afalg"], "ARIA": ["/aria/"], "BF": ["/bf/"], "BLAKE2": ["blake2"],
    "CAMELLIA": ["camellia"], "CAST": ["/cast/"], "CHACHA": ["chacha"],
    "CMAC": ["cmac"], "CMP": ["/cmp/"], "CMS": ["/cms/"], "CT": ["ct_log"],
    "DES": ["/des/"], "DH": ["/dh/"], "DSA": ["/dsa/"], "DTLS": ["dtls"],
    "EC": ["/ec/"], "EC2M": ["ec2m"], "ECX": ["/ec/curve25519", "curve448"],
    "ENGINE": ["engine"], "ERR": ["/err/"], "GOST": ["gost"], "IDEA": ["/idea/"],
    "MD4": ["md4"], "MDC2": ["mdc2"], "ML_DSA": ["mldsa", "ml_dsa"],
    "ML_KEM": ["mlkem", "ml_kem"], "MODULE": ["/module"], "OCB": ["ocb"],
    "OCSP": ["ocsp"], "POLY1305": ["poly1305"], "PSK": ["/psk"], "QUIC": ["quic"],
    "RC2": ["/rc2/"], "RC4": ["/rc4/"], "RC5": ["/rc5/"], "RFC3779": ["rfc3779"],
    "RMD160": ["ripemd"], "SCRYPT": ["scrypt"], "SEED": ["/seed/"],
    "SIPHASH": ["siphash"], "SIV": ["siv"], "SM2": ["sm2"], "SM4": ["sm4"],
    "SRP": ["srp"], "SRTP": ["srtp"], "SSL": ["ssl/"], "SSL3_METHOD": ["ssl3"],
    "SSL_TRACE": ["ssltrace", "ssl_trace"], "THREADS": ["threads"],
    "TLS1_3": ["tls13", "tls1_3"], "TS": ["/ts/"], "WHIRLPOOL": ["whirlpool"],
    "COMP": ["/comp/"], "BROTLI": ["brotli"], "ZSTD": ["zstd"], "ZLIB": ["zlib"],
}

# features that are policy switches, not source-level ones
ALWAYS = {
    "OPENSSL_NO_ASM": False,       # keep asm off: EDK2 builds C only here
    "OPENSSL_NO_STDIO": True,
    "OPENSSL_NO_SOCK": True,
    "OPENSSL_NO_POSIX_IO": True,
    "OPENSSL_NO_FILENAMES": True,
    "OPENSSL_NO_DEPRECATED": True,
    "OPENSSL_NO_DYNAMIC_ENGINE": True,
    "OPENSSL_NO_STATIC_ENGINE": True,
    "OPENSSL_NO_AUTOLOAD_CONFIG": True,
    "OPENSSL_NO_AUTOERRINIT": True,
    "OPENSSL_NO_MULTIBLOCK": True,
    "OPENSSL_NO_KTLS": True,
    "OPENSSL_NO_NEXTPROTONEG": True,
    "OPENSSL_NO_UI_CONSOLE": True,
    "OPENSSL_NO_SRP": True,
    "OPENSSL_NO_SCTP": True,
    "OPENSSL_NO_DGRAM": True,
    "OPENSSL_NO_UNIX_SOCK": True,
    "OPENSSL_NO_COMP": True,
    "OPENSSL_NO_BROTLI": True,
    "OPENSSL_NO_ZSTD": True,
    "OPENSSL_NO_ZLIB": True,
}

defines = []


def add(d):
    if d not in defines:
        defines.append(d)


for name, markers in MARKERS.items():
    if any(m in inf_l for m in markers):
        continue            # sources present -> feature compiled in
    add("OPENSSL_NO_" + name)

for d, on in ALWAYS.items():
    if on:
        add(d)

lines = [
    "/* Generated for the EDK2 UEFI build - see tools/gen_openssl_conf.py. */",
    "#ifndef OPENSSL_CONFIGURATION_H",
    "#define OPENSSL_CONFIGURATION_H",
    "#pragma once",
    "",
    "#ifdef __cplusplus",
    'extern "C" {',
    "#endif",
    "",
    "#ifdef OPENSSL_ALGORITHM_DEFINES",
    "#error OPENSSL_ALGORITHM_DEFINES no longer supported",
    "#endif",
    "",
    "# ifndef OPENSSL_SYS_UEFI",
    "#  define OPENSSL_SYS_UEFI 1",
    "# endif",
    "# define OPENSSL_CONFIGURED_API 10101   /* EDK2 passes --api=1.1.1 */",
    "",
]
for d in sorted(defines):
    lines += ["# ifndef " + d, "#  define " + d + " 1", "# endif"]
lines += [
    "",
    "# undef I386_ONLY",
    "",
    "# define RC4_INT unsigned int",
    "",
    "#if defined(OPENSSL_NO_COMP) || (defined(OPENSSL_NO_BROTLI) && defined(OPENSSL_NO_ZSTD) && defined(OPENSSL_NO_ZLIB))",
    "#define OPENSSL_NO_COMP_ALG",
    "#else",
    "#undef OPENSSL_NO_COMP_ALG",
    "#endif",
    "",
    "#ifdef __cplusplus",
    "}",
    "#endif",
    "",
    "#endif /* OPENSSL_CONFIGURATION_H */",
    "",
]
OUT.write_bytes(("\n".join(lines)).encode("utf-8"))
print(f"wrote {OUT} ({len(defines)} defines)")
print("disabled:", ", ".join(sorted(defines)))
