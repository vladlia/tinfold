# Firebase for Tinfold

**Status:** [phase 1](#phases), checking tokens with keys that the program gives, is done in `libs/firebase/auth.tin`. Phase 3's requests for email and password are done in `libs/firebase/sign_in.tin`. The library also builds Firestore and Auth Admin requests.

A small library for [Firebase Authentication](https://firebase.google.com/docs/auth): signing people in by email or Google, and checking who they are. It uses Firebase's [web API](https://firebase.google.com/docs/reference/rest/auth) through the [HTTP client](HTTP-CLIENT.md) and [TLS](TLS.md), all in Tinfold.

## Recommendation

1. **Two parts that don't need each other:** signing in, which a server does for its website and apps, and checking tokens, for a server that receives Firebase's tokens from somewhere else.
2. **The server checks tokens itself,** with Google's public keys. It doesn't ask Google about each one.
3. **The library makes requests and reads replies, but sends nothing.** The program sends them, and can wait or use events.
4. **It is a [source library](LIBRARIES.md) in `libs/firebase/`,** because it is about one company's service. `std` gets only the general parts. Its `tinfold.json` names it `firebase`, the repository's `tinfold.json` adds it as a local `path`, and programs import `"firebase:auth"`. Like every external library, it may import only `std`: no `@internal` and no `asm`.

## Firestore and Auth Admin endpoints

In v0.2.0, pass a borrowed endpoint in place of the project and token arguments to Firestore CRUD, query and commit builders and to `admin.delete_user`. The Firestore transaction module shares `firestore.Endpoint` and keeps its existing wrappers and `custom_endpoint` constructor.

```tin
import firestore "firebase:firestore"

ep := firestore.default_endpoint(project_id, access_token);
page := firestore.list_docs(&ep, b"users", 50, page_token)?;
defer firestore.wipe(&!page);
req := firestore.request(&page, &!headers);
```

Builders validate configuration when preparing requests. Production requires a token. For emulators use the corresponding module's `emulator_endpoint(base_url, project_id, access_token)` with a trusted HTTP or HTTPS projects prefix. An empty token omits Authorization on emulator hosts. The production host still requires a token when supplied as a custom base. Firestore typically uses `http://localhost:8080/v1/projects/`. Auth Admin uses its own `AdminEndpoint`, for example with `http://localhost:9099/identitytoolkit.googleapis.com/v1/projects/`. Keep the prepared request and two header slots alive while sending. Always defer the module's `wipe`, including in emulator code.

`list_docs` and `list_collection_ids` omit an empty first-page token. Collection paths have an odd number of nonempty segments. Document paths have an even number. An empty document path lists root collections. `delete_resource` takes a raw document name from the same project and default database, checks alternating collection and document segments, and URL-encodes each segment once. The application is responsible for authorization and traversing subcollections.

## Firestore pages and guarded commits

Use `firebase:firestore.list_docs(&ep, collection, page_size, token)` with an empty initial token. The builder already URL-encodes tokens. For each reply call `check_status(status, body)`, parse the successful JSON once and call `read_page(&doc)`. The returned `Page.documents` is an optional JSON array handle and `next_token` borrows the document. An omitted array means zero rows. Stop only on an empty token. Build the next request before releasing the document. Reject malformed envelopes and limit pages and reply bytes in the caller.

Use `firebase:firestore_commit.write_precondition(&!out, condition)` immediately after the update or delete member of a Write and before its closing brace. It appends a comma and `currentDocument`. Use one guard per Write. `Precondition.Exists(false)` requires absence, `Exists(true)` requires presence and `UpdateTime(stamp)` preserves the original UTC timestamp and checks [Firestore microsecond alignment](https://firebase.google.com/docs/firestore/reference/rest/v1/Precondition) before encoding it. Discard partial output on encoding errors. Send the completed writes array using `firestore.commit` or `firestore_tx.commit_tx_ep` for a transaction.

`firestore_commit.commit_outcome(status, body, write_count)` checks a successful commit timestamp and one result object per write. Pass status zero for a lost response. Handle all three outcomes.

- `Confirmed` means the server acknowledged the batch.
- `Rejected(err)` reuses `check_status` for recognized client errors, including expired credentials, failed preconditions, conflicts and quota limits.
- `Unknown` includes transport loss, HTTP 408, server failures and malformed acknowledgements. Reconcile before replaying. The existing `is_retryable` helper cannot establish whether a commit took effect.

See the [offline REST fixture](../evals/firebase/service_account/firestore_rest.tin). No provider credentials are needed.

## Who uses it

| Program | Part |
| --- | --- |
| [TinStudy server](TINSTUDY-SIGN-IN.md) | Signing in. It gets the email and password from its website or the Mac app, asks Firebase itself, and gives them a session of its own, signed with HMAC |
| Command-line programs and tests | Signing in, and checking tokens |
| The Mac app and the website | Neither. They talk only to the TinStudy server |

The server doesn't need `check` or Google's keys: Firebase's answer comes straight to it over a verified connection. Checking tokens stays as a library for programs that receive tokens from elsewhere.

## Checking tokens

```tin
import firebase "firebase:auth"

keys := firebase.keys(b"my-project")?;                 // none yet
firebase.read_keys(&!keys, &text, refresh_at)?;        // Google's answer, and when to fetch it again
firebase.refresh_at(&keys);

user := firebase.check(&keys, token, now)?;            // in the caller's scope
user.id; user.email; user.email_verified; user.expires;
```

- **`read_keys` takes the body of Google's answer** and the time its `Cache-Control` gives. Use `auth.parse_cache_max_age(cache_control)` to read the lifetime in seconds and add it to the current time with checked arithmetic. If the text can't be read, the old keys stay.
- **`user.id` and `user.email` are byte buffers;** `email` is empty if the account has none.
- **`check` works in an arena of its own,** freed when it returns, so a server that checks a token for each request doesn't grow. Only the `User` goes to the caller's scope.
- **Measured** against Rust's [`jsonwebtoken`](https://crates.io/crates/jsonwebtoken) 12 with aws-lc, for a 2,048-bit key on an M-series Mac: about 12.5 µs a check for both, and 2.4 MB at most for 20,000 checks, against 2.75 MB. Reading two keys takes about 50 µs, which includes reading their certificates.

`check` follows [Firebase's rules](https://firebase.google.com/docs/auth/admin/verify-id-tokens), with the cheapest first: its shape, `RS256` and a known key, project and issuer, the times, and last the signature. `now` is a parameter, so tests can choose the time.

| `TokenErr` | Meaning |
| --- | --- |
| `Malformed`, `WrongProject`, `BadSignature` | Not a token for us |
| `Expired`, `NotYetValid` | Right, but not now |
| `UnknownKey` | The keys may be old: get them again, at most every 5 minutes |
| `NoKeys` | They haven't arrived yet |
| `OutOfMemory` | Memory for the user ran out |

`read_keys` fails with `KeysErr.Malformed` for anything but an object of 1 to 16 names and certificates with RSA keys of at least 2,048 bits, or `KeysErr.OutOfMemory`.

- **Clocks may differ by 60 seconds,** as the TinStudy server's sign-in allows: a token is accepted until 60 s after `exp`, and when `iat` and `auth_time` are at most 60 s ahead.
- **The algorithm is fixed.** The token can't choose another one or `none`, the best-known mistake with such tokens.
- **The keys come as certificates,** the documented format. The [certificate reader](TLS.md#parts) for TLS gets the key out of them.
- **Google says how long keys are valid** in `Cache-Control`. The last answer had 5.6 hours left.
- **No switch accepts unsigned tokens.** Firebase's emulator makes only those, so tests of `check` sign with a key of their own.

### Why not ask Google?

| | Check it ourselves | [`accounts:lookup`](https://firebase.google.com/docs/reference/rest/auth) |
| --- | --- | --- |
| Time | About 0.1 ms, [calculated](TLS.md#speed) | One request to Google, 43 to 60 ms in our test |
| Google can't be reached | Goes on with the keys it has | Nobody gets in |
| Learns that an account was disabled or deleted | When the token ends, within an hour | At once |
| Google learns about each use | No | Yes |
| Code | RSA and certificates, which TLS needs anyway | None |

**Ourselves.** `lookup` was attractive as long as RSA had to be written only for this. A program that must notice a disabled account at once can add `firebase.lookup_request`.

## Signing in

Each action is a pair of functions, one that makes the request and one that reads the reply. The program sends the request itself with `std:http/client`: with `client.send`, or with `start`, `take` and `next` on its own loop, and gives the reader the reply's status and body.

```tin
api := sign_in.Api { base = sign_in.GOOGLE, key = api_key };
request := sign_in.sign_in(&api, email, password)?;
reply := client.send(&sign_in.request(&request))?;
sign_in.wipe(&!request);
session := sign_in.read_session(reply.status, reply.body[..])?;
session.id; session.email; session.id_token; session.refresh_token; session.expires_in;
```

| Function | Request | Reply |
| --- | --- | --- |
| `sign_up(&api, email, password)` | `accounts:signUp` | `read_session` |
| `sign_in(&api, email, password)` | `accounts:signInWithPassword` | `read_session` |
| `send_password_reset(&api, email)` | `accounts:sendOobCode` | `read_reset` |
| `lookup(&api, id_token)` | `accounts:lookup` | `read_account`: `id`, `email`, `email_verified`, `disabled` |
| `sign_in_with_google` | `accounts:signInWithIdp`, with the token from Google | Planned, phase 4 |
| `new_token` | `securetoken.googleapis.com/v1/token` | Planned |
| `change_password`, `delete_account` | `accounts:update`, `delete` | Planned |

`Api` has the address of the service and the project's web API key. The address is `sign_in.GOOGLE`, or the emulator's, `http://127.0.0.1:9099/identitytoolkit.googleapis.com/v1/`. The address must end in `/` and have no query. Plain `http` is accepted only for `localhost` and 127.x.x.x. Anything else gives `InsecureAddress` before anything is sent. `send_verification` isn't built: new accounts get a random password and then the password reset email, which verifies the address too.

**Errors.** Firebase answers with a code, such as `EMAIL_EXISTS`, which a [table](DECISIONS.md#6-names-live-in-data-tables) turns into a `SignInErr`: `WrongCredentials`, `Disabled`, `EmailTaken`, `TooManyAttempts` or `Other`, besides `Malformed`, `InsecureAddress` and `OutOfMemory`. A code may go on after ` : `, as `TOO_MANY_ATTEMPTS_TRY_LATER : …` does; any other text after a code makes it `Other`. New projects [don't say whether an address exists](https://cloud.google.com/identity-platform/docs/admin/email-enumeration-protection), so `sign_in` has one error for a wrong address and a wrong password.

### Google, through the server

As [Google describes for web servers](https://developers.google.com/identity/protocols/oauth2/web-server), with PKCE as well:

1. `firebase.google_start` makes a random `state`, nonce and PKCE secret, and the address of Google's page, with a redirect to the server's own address.
2. The website or the app opens that page.
3. Google sends the browser back to the server with a code. A wrong or reused `state` is refused.
4. `firebase.google_code` exchanges the code at `oauth2.googleapis.com` for a Google token, with the server's client secret and the PKCE secret.
5. `sign_in_with_google` turns that into a Firebase session, and the server gives its own.

### Secrets

- **The library stores nothing** and never logs a token or password.
- **The program decides** where the refresh token stays. The server keeps it, or nothing, and gives its clients only its own session.
- **`https` is checked first,** so a password never leaves for the wrong server.
- **The password is in three places:** the program's own buffer; `Prepared.body`, which `sign_in.wipe` overwrites once the reply has come; and the request that `std:http/client` writes, which the client wipes as soon as the call ends, by its reply, failing, timing out or being cancelled, and when it grows or closes. TLS encrypts its copy in place, so only ciphertext stays in its buffers.

## Administration

Disabling accounts, [custom claims](https://firebase.google.com/docs/auth/admin/custom-claims) and signing somebody out everywhere need a [service account](https://developers.google.com/identity/protocols/oauth2/service-account): a private key that signs a request for an access token, which lasts an hour.

**Not now,** for two reasons. Signing with a private RSA key must not leak it through timing, which is harder than checking. And such a key gives full control over all accounts, so a server that doesn't have it can't lose it. The TinStudy server doesn't need it, because [its settings have the list of people](TINSTUDY-SIGN-IN.md#who-may-use-the-server).

## What `std` gets

| Addition | Also useful for |
| --- | --- |
| `std:base64`, both alphabets | TLS certificates |
| `std:crypto/rsa`, `x509`, random bytes, time of day | [TLS](TLS.md) |
| `std:url`, encoding of forms | [HTTP client](HTTP-CLIENT.md) |

The library itself is about 500 lines (*estimate*).

## Tests

In `evals/firebase/`, an optional suite that `evals/suites.txt` runs when `libs/firebase*` changes, without a network. They move to `libs/firebase/evals/` once `tinfold eval` exists ([Libraries §6.4](LIBRARIES.md#64-per-library-evals-directories-tinfold-eval)):

- **Tokens** signed in advance with a test key: right, expired, from the future, another project or issuer, no `sub`, `alg` of `none` and `HS256`, an unknown key, a changed payload, damaged text, and very long.
- **Keys:** changed, damaged, endless, and an answer without `Cache-Control`.
- **Requests** exactly as documented, including quotes and other alphabets in passwords.
- **Replies:** each error code, an unknown one, missing fields, and text that isn't JSON.
- **Google sign-in:** a wrong `state`, a second request, and nobody coming back.

**Against [Firebase's emulator](https://firebase.google.com/docs/emulator-suite/connect_auth),** when it is installed: sign up, verify, sign in, new token, change the password, delete.

**By hand before the first use:** a real project, with a password and with Google.

## Phases

| Phase | What | Needs |
| --- | --- | --- |
| 1, done | `check`, with keys from a file | [TLS phases 1 to 3](TLS.md#phases): signatures and certificates, but no connection |
| 2 | Keys from Google. Dropped until something needs it | `https` |
| 3 | **Done** for email and password: `sign_up`, `sign_in`, `send_password_reset` and `lookup`, over `https` or plain HTTP to the local emulator. `sign_in_with_google` moves to phase 4, and `send_verification` isn't needed | [HTTP client phases 1–3](HTTP-CLIENT.md#phases), HMAC-SHA-256 for the server's own sessions |
| 4 | Google: the server exchanges the code itself, with a client secret and PKCE, and a redirect to its own address | Phase 3 and `https` |
| 5 | Administration | A private-key signature, and a need |

## Open decisions

| Decision | Recommendation |
| --- | --- |
| Build signing in now? | After checking tokens. No program of ours needs it yet, except tests |
