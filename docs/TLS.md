# TLS in Tinfold

**Status:** [phases 1 to 4](#phases) are done: primitives, signatures, certificate checking, and sans-I/O TLS 1.3 (`TLS_CHACHA20_POLY1305_SHA256` with X25519). The [separate security review](#risk) (phase 5) stays open before real passwords.

`https` for Tinfold programs, written in Tinfold. The [HTTP client](HTTP-CLIENT.md) uses it, and [Firebase](FIREBASE.md) needs it.

## Recommendation

1. **Everything is in Tinfold.** A program still links [only the system C library](DECISIONS.md#5-self-hosting-and-native-execution), on macOS and Linux.
2. **The system gives three things:** random bytes, the time of day, and its file of trusted authorities.
3. **Only TLS 1.3, only the client, and one cipher at first:** ChaCha20-Poly1305 with X25519. It is the smallest set, and all ten hosts that we tried accept it.
4. **No option turns the certificate check off.**
5. **Not used for anything secret until the [tests](#tests) pass.** This is the price of writing it ourselves, see [Risk](#risk).

## Why this set is enough

We connected with only this cipher and X25519 on 24 December 2026. All of these accepted it: `identitytoolkit`, `securetoken`, `www`, `oauth2` and `firestore` at `googleapis.com`, and the sites of GitHub, Anthropic, Cloudflare, Apple and AWS.

| Part | First version | Later, if needed | Never |
| --- | --- | --- | --- |
| Version | [TLS 1.3](https://www.rfc-editor.org/rfc/rfc8446) | | 1.2 and older |
| Cipher | ChaCha20-Poly1305 | AES-128-GCM, with the processor's AES instructions | AES in plain code: its tables leak the key through timing |
| Key exchange | X25519 | P-256, and X25519 with ML-KEM against quantum computers | |
| Server's signature | ECDSA P-256 and P-384, RSA-PSS | Ed25519 | RSA PKCS #1 |
| Certificates | RSA of 2,048 to 4,096 bits, ECDSA P-256 and P-384, SHA-256, SHA-384 and SHA-512 | | SHA-1 |
| Other | Key updates, server names | Resuming a session | Early data (0-RTT), renegotiation |

- **The standard asks for more:** AES-128-GCM and P-256 key exchange are [mandatory](https://www.rfc-editor.org/rfc/rfc8446) for full compliance. A server that offers only those gets a clear error, `NoCommonCipher`. AES is the first addition.
- **P-384 and SHA-384 can't wait:** of the 123 authorities in macOS's file, 17 have a P-384 key, and GitHub's and Apple's chains use one or both.
- **Resuming saves little,** because the HTTP client keeps connections open.

## Parts

| Module | Contents | Size (*estimate*) |
| --- | --- | --- |
| `std/crypto/chacha`, `poly1305` | The cipher and its check value | 250 lines |
| `std/crypto/x25519` | Key exchange | 150 |
| `std/crypto/hkdf` | Keys from secrets | 60 |
| `std/crypto/rsa`, `ecdsa`, `curves`, `modulus`, `digest`, `der`, and `std/sha512` | [Checking signatures](#checking-signatures) | 1,425, done |
| `std/crypto/x509` | Reading and checking certificates | 550 |
| `std/tls` | Handshake and records | 800 |

About 2,500 lines, and perhaps 100 KB in a program that uses `https`. A program that doesn't has none of it, because unused functions aren't linked.

`std/crypto` checks signatures and does key exchange, which has uses besides TLS: Firebase's tokens need `rsa`.

## Speed

Measured with `--release` on Apple Silicon (verified against RFC 8439, RFC 7748, and RFC 5869 vectors):

| Operation | Tinfold | Rust `ring 0.17.14` | OpenSSL 4.1.0 |
| --- | --- | --- | --- |
| ChaCha20-Poly1305 AEAD (64 MiB, 16 KiB records) | 2,375–2,438 MB/s | 1,835 MB/s | 2,359 MB/s |
| X25519 scalar mult (1,000 ops) | 20–21 µs/op | 20 µs/op | 23 µs/op |
| SHA-256, as it is in `std` | 457 MB/s | — | — |
| Checking an RSA-2048 signature (prepared key) | ~12 µs | ~10 µs | — |
| Checking an ECDSA signature, P-256 and P-384 | 0.04 and 0.15 ms | 0.03 and 0.32 ms | — |

ChaCha20-Poly1305 uses portable 8-wide `u32` SIMD intrinsics software-pipelined with 4-way radix-$2^{44}$ Poly1305, and `std/crypto/roots` keeps a prepared key per authority so chain checks avoid re-precomputing `rsa.Key`. **A new connection therefore costs less than 1 ms of processor time** (two X25519 operations plus signature checks). The network takes much longer: to Google, the handshake took 27 to 40 ms in our test. After that, a kept connection costs only the cipher.

## API

TLS never touches a socket. It turns bytes into other bytes, so it works with the [event loop](NET.md), with plain sockets, and in tests without a network.

```tin
import tls "std/tls"

s := tls.connect(b"example.com", &roots)?;   // a Session, with its own buffers
defer tls.close(s);                          // forgetting it is an error (E0415)

tls.receive(&!s, bytes)?;                    // what arrived from the network
tls.outgoing(&s);                            // what to send to the network now
tls.received(&s);                            // decrypted bytes, lent until the next `receive`
tls.send(&!s, bytes)?;                       // encrypts, for `outgoing`
tls.is_open(&s);                             // the server is checked, and data may flow
```

- **`send` before `is_open` returns `NotOpen`.** A password can't leave before the certificate has been checked.
- **`TlsErr` says what went wrong:** `UnknownAuthority`, `WrongName`, `Expired`, `BadCertificate`, `BadSignature`, `NoCommonCipher`, `Refused` by the server, `Damaged` or `CutOff`.
- **`CutOff`** means that the connection ended without TLS's own goodbye, so somebody may have shortened the data.
- **`close` overwrites the keys.**

**Memory:** a record has up to 16 KiB, so an open session needs about 17 KiB to receive, and is decrypted in place. Sending uses pieces of 4 KiB. The handshake works in an arena of at most 64 KiB, which is freed when it is done. For comparison, a connection of OpenSSL took 101 KiB in our test, and at most 183 KiB in the handshake.

## Checking signatures

```tin
import digest "std/crypto/digest"
import ecdsa "std/crypto/ecdsa"
import rsa "std/crypto/rsa"

key := rsa.key(n, e)?;                       // none for a weak or senseless key
rsa.verify_pkcs1(&key, digest.Hash.Sha256, message, signature)   // RS256
rsa.verify_pss(&key, digest.Hash.Sha256, message, signature)     // PS256, TLS 1.3
ecdsa.verify(ecdsa.Curve.P256, point, digest.Hash.Sha256, message, signature)
```

- **The answer is a `bool`,** and everything wrong is `false`: another length, another form, a key that isn't on the curve. A program can't do anything different for each.
- **They take the message, not its hash.** So nobody can check a signature of a hash that they never compared with the message.
- **RSA keys** have 2,048 to 4,096 bits, in steps of 32, and an odd exponent from 3 up to 32 bits. The salt of PSS is as long as the hash, as TLS and tokens use it.
- **Nothing is allocated.** A key has about 1 KiB. Keep it: preparing it takes longer than a check.
- **The time depends on the numbers.** All of them are public. Don't use `modulus` or `curves` for a secret.

**How it is fast:** numbers have 64-bit digits, and products stay in [Montgomery's form](https://en.wikipedia.org/wiki/Montgomery_modular_multiplication). `curves` has its own code for each curve, made by the compiler from one source with the number of digits as a parameter. Both multiples of points share their doublings, and a table of eight odd multiples for each point leaves an addition for every sixth bit on average.

**Compared with Rust's [ring](https://github.com/briansmith/ring) 0.17.14,** which has hand-written assembly for most of this. In thousands of processor cycles for a check, on an Apple M5, with the RSA key prepared each time:

| Check | Before | Now | `ring` |
| --- | --- | --- | --- |
| ECDSA P-256 | 1,898 | 183 | 117 |
| ECDSA P-384 | 5,711 | 698 | 1,458 |
| RSA 2,048 bits | 518 | 55 | 45 |
| RSA 2,080 bits | 523 | 61 | 107 |
| RSA 3,072 bits | 1,166 | 109 | 97 |
| RSA 4,096 bits | 2,038 | 187 | 170 |

- **Same answers:** of the 19,411 cases below, `ring` can check 15,560 and agrees on all but one. That is an RSA key with 2,047 bits, which we refuse on purpose.
- **Memory:** a check allocates nothing. The benchmark program is 275 KB (was 146 KB; `ring`'s is 765 KB) and peaks at 1.7 MB of resident memory (1.9 MB for `ring`).
- **What is left:** `ring` reduces modulo P-256's prime with assembly that uses the processor's carry in ways LLVM doesn't find, and has 150 KB of points computed in advance.

**Tested** before it was merged against 19,411 generated cases, all with the right answer. 90 are [NIST's](https://csrc.nist.gov/projects/cryptographic-algorithm-validation-program). OpenSSL made the others, most of them then damaged or forged, in about 70 ways. We also damaged 25 places in the code, one at a time, and the cases noticed 20. The evals notice two more, an RSA exponent of 1 and a length in DER with zeros in front. Nothing can notice the other three:

- **Zero in an ECDSA signature.** The sum of points is then infinity, or has another x.
- **A key that isn't on the curve.** Its signatures don't match. The check stays, because the formulas promise nothing for such points.
- **A sum at infinity.** Nobody can make such a signature without the key's secret. The check stays for the same reason.

The evals keep the cases that matter most.

## Checking the server

`chain.check(certs, host, now, &roots)` in `std/crypto/chain` does steps 1 to 5, as in [RFC 5280](https://www.rfc-editor.org/rfc/rfc5280). `std/crypto/x509` reads one certificate, and `std/crypto/roots` the trusted authorities. Step 6 belongs to `std/tls`.

1. Each certificate is signed by the next one, up to an authority in the system's file. At most 6, with at most 64 KiB in total.
2. Today is within the dates of each.
3. The name matches a DNS name in the certificate. A `*` stands for the whole first part only. The old "common name" isn't used, and a bare IP address is refused.
4. Those in between may sign others (`basicConstraints`, `keyUsage`), and the first is for servers (`extKeyUsage`).
5. An unknown extension that is marked critical fails, and so does any name constraint: none is checked yet.

The certificates after the first may come in any order, and each path through them is tried until one reaches a trusted authority, so a cross-signed authority whose root isn't trusted doesn't hide one whose root is. An authority's new key that it signed itself doesn't count toward a path length. A trusted authority's own dates and signature aren't checked, as in [webpki](https://github.com/rustls/webpki), so one signed with SHA-1 still counts. When no path works, the error is the most specific one met on any path: `BadSignature`, then `Expired`, `BadCertificate` and `UnknownAuthority`.
6. The server signed this very handshake with the certificate's key.

**Not checked:** whether a certificate has been revoked. This is common for programs other than browsers, but a stolen key stays usable until its certificate expires.

### Trusted authorities

| System | File |
| --- | --- |
| macOS | `/etc/ssl/cert.pem`, part of the system: 123 authorities, 323 KB |
| Debian and Ubuntu | `/etc/ssl/certs/ca-certificates.crt`, from the package `ca-certificates` |

- **The certificates stay in memory as DER,** 133 KiB for macOS's 123, with an index of a hash of each subject, its start and its length. A certificate is read when a server needs it. Keeping only places in the file would need reading at an offset, which `std/file` doesn't have. Loading takes 0.45 ms and 2.3 MB at most, as with webpki (0.45 ms, 2.2 MB).
- **Another file:** `SSL_CERT_FILE`, or `tls.roots(path)` in the program, which wins. Both read and check it the same way.
- **An authority that someone adds to the Mac's keychain isn't seen,** such as one of a company's proxy. They set the file instead.
- **We don't pin Google's certificates.** Google [asks not to](https://pki.goog/faq/), because they change.

## What Tinfold has for it

| Library | For |
| --- | --- |
| `random.fill(&!bytes)?` | Keys. It uses [`getentropy`](https://man7.org/linux/man-pages/man3/getentropy.3.html), which both systems have. If it fails, there is no connection |
| `time.unix_now()`, `time.date_of(unix)` and `time.unix_of(date)` | A certificate's dates, in UTC from 1970 to 9999. An earlier date gives `none`, and the certificate is then refused |
| `mem.wipe(&!bytes)` | Overwrites a secret, and the optimizer may not remove it. It can't reach copies |
| `hmac.key(secret)`, `hmac.sign` and `hmac.verify` in `std/crypto/hmac` | HMAC-SHA-256, the base of HKDF. `verify` compares in constant time. A key hashes its padded blocks once, so each tag after that costs two fewer compressions. Against Rust's `hmac` 0.12 with `sha2` 0.10 in software on an M-series Mac, a million 68-byte tags with a prepared key take 2,250 M cycles against 1,730 M, and 160 MB takes 1,720 M against 1,430 M, with the same memory (1.6 and 18.4 MB). The rest is code generation: each block zeroes about 800 bytes of temporaries, and its 16 reads keep their bounds checks because `compress` takes a slice |

Each uses a row of the [builtin table](DECISIONS.md#6-names-live-in-data-tables). The Rust seed has them too, because the interpreter is part of the compiler and uses them.

## Risk

**New cryptographic code that no expert has reviewed is a real risk.** A mistake doesn't look like one: pages load, and somebody else can read or change them. Two well-known projects have shown that a language can do this itself: [Go](https://pkg.go.dev/crypto/tls) and [Zig](https://ziglang.org/documentation/master/std/).

What limits it here:

- **A small target.** One version, one cipher, only the client, and no server key to steal. The secrets are the keys of one connection.
- **Checking has no secrets.** RSA, ECDSA and certificates work with public data, so timing doesn't matter there. Only X25519, HKDF, ChaCha20 and Poly1305 need care.
- **Those four** use no branch and no index that depends on a secret, and `num.wrapping_*` instead of checked sums.
- **Tinfold checks bounds.** A bad length ends in an error, not in a leak like Heartbleed.
- **A second opinion:** a separate review before it carries passwords or tokens.

**If this turns out badly,** the API can stay and call the system instead: Apple's Network framework on the Mac, and OpenSSL on Linux. That means two implementations and a new dependency on Linux, so it is only the way out.

## Tests

Evals never use the network.

- **Known values:** the RFCs, and [Wycheproof](https://github.com/C2SP/wycheproof), a collection of the mistakes that others have made. It covers all the algorithms here.
- **Certificates:** [x509-limbo](https://github.com/C2SP/x509-limbo), and our own: wrong name, expired, not yet valid, unknown authority, one that may not sign, a loop, and a chain in the wrong order.
- **Recorded handshakes,** cut at every byte, delivered one byte at a time, and with every byte changed once. Each must end in an error, never in a panic or an endless wait.
- **Against another implementation:** `openssl s_server` on this machine, with key updates, large replies and a sudden end. It needs a `requires=` token, because not every machine has it.
- **Timing:** on Linux, Valgrind can treat the secrets as uninitialized memory. It then reports each branch and index that depends on one. This checks what LLVM really made of the code.
- **Random input** to the certificate reader and the handshake, for a fixed time.
- **By hand, not in the gate:** the ten hosts above.

## HTTPS for servers

`std/http` could serve `https` itself, with the same records and handshake. It would also need a private key: reading it, signing without leaking it through timing, and changing certificates while running.

**Not now.** For the TinStudy server, DigitalOcean does this in front of it. It comes last, when a program needs it.

## Phases

| Phase | What | Useful by itself |
| --- | --- | --- |
| 1, done | Random bytes, time of day, `@wipe` | Yes |
| 2, done | `std/crypto`: signatures, `hmac`, `hkdf`, `aead` (ChaCha20-Poly1305), `x25519` | Checks Firebase's tokens |
| 3, done | Certificates (`x509`, `chain`, `roots`, `host`) and `std/base64` | Checks a server's chain |
| 4, done | `std/tls` (TLS 1.3 client, `TLS_CHACHA20_POLY1305_SHA256`, X25519) | `https` in the [HTTP client](HTTP-CLIENT.md) |
| 5 | The separate review | Needed before real passwords |
| 6 | AES-128-GCM, and faster multiplication | More servers, more speed |
| 7 | HTTPS for servers | |

## Open decisions

| Decision | Recommendation |
| --- | --- |
| Only TLS 1.3? | Yes. TLS 1.2 would add old ciphers and many past mistakes. A server without 1.3 can't be reached |
| AES in the first version? | No. No host that we tried needs it |
| Who reviews it? | A person with experience in cryptography, if you know one. Otherwise two independent model reviews, which is weaker |
