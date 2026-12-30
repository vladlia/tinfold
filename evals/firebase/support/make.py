#!/usr/bin/env python3
# Makes the keys and tokens that tokens/check.tin reads: a key list in Google's format and
# tokens signed as Firebase signs them. Needs OpenSSL. The private keys live only in a
# temporary directory.
import base64, json, os, subprocess, tempfile

PROJECT = "demo-project"
IAT = 1798761600

def b64(data):
    return base64.urlsafe_b64encode(data).rstrip(b"=").decode()

def run(*args, data=None):
    return subprocess.run(args, input=data, capture_output=True, check=True).stdout

def key_pair(tmp, name, bits=2048):
    key = os.path.join(tmp, name + ".key")
    run("openssl", "genpkey", "-quiet", "-algorithm", "RSA", "-pkeyopt", f"rsa_keygen_bits:{bits}", "-out", key)
    pem = run("openssl", "req", "-new", "-x509", "-key", key, "-subj", "/CN=securetoken.system.gserviceaccount.com",
              "-not_before", "20260101000000Z", "-not_after", "20360101000000Z", "-sha256")
    return key, pem.decode()

def token(key, header, claims):
    text = b64(json.dumps(header).encode()) + "." + b64(json.dumps(claims).encode())
    return text + "." + b64(run("openssl", "dgst", "-sha256", "-sign", key, data=text.encode()))

def claims(**changes):
    c = {"iss": "https://securetoken.google.com/" + PROJECT, "aud": PROJECT, "auth_time": IAT - 100,
         "user_id": "u1", "sub": "u1", "iat": IAT, "exp": IAT + 3600, "email": "ada@example.test",
         "email_verified": True, "firebase": {"identities": {}, "sign_in_provider": "password"}}
    c.update(changes)
    return {k: v for k, v in c.items() if v is not None}

with tempfile.TemporaryDirectory() as tmp:
    one, one_pem = key_pair(tmp, "one")
    two, two_pem = key_pair(tmp, "two")
    stranger, _ = key_pair(tmp, "stranger")
    big, big_pem = key_pair(tmp, "big", 4096)
    with open("keys.json", "w") as f:
        json.dump({"k1": one_pem, "k2": two_pem, "k3": big_pem}, f, indent=2)
    head = {"alg": "RS256", "kid": "k1", "typ": "JWT"}
    good = token(one, head, claims())
    h, p, s = good.split(".")
    other = b64(json.dumps(claims(sub="u2")).encode())
    cases = [
        ("right", good),
        ("second key", token(two, dict(head, kid="k2"), claims())),
        ("4096-bit key", token(big, dict(head, kid="k3"), claims())),
        ("128 characters", token(one, head, claims(sub="\u00e9" * 65 + "x" * 63))),
        ("no email", token(one, head, claims(email=None, email_verified=None))),
        ("expired", token(one, head, claims(iat=IAT - 7200, exp=IAT - 3600))),
        ("from the future", token(one, head, claims(iat=IAT + 600, exp=IAT + 4200))),
        # Checked at IAT + 60, with 60 s allowed for clocks that differ.
        ("ended 59 s ago", token(one, head, claims(iat=IAT - 3600, exp=IAT + 1))),
        ("ended 60 s ago", token(one, head, claims(iat=IAT - 3600, exp=IAT))),
        ("issued 60 s ahead", token(one, head, claims(iat=IAT + 120, exp=IAT + 3720))),
        ("issued 61 s ahead", token(one, head, claims(iat=IAT + 121, exp=IAT + 3721))),
        ("sign-in in the future", token(one, head, claims(auth_time=IAT + 600))),
        ("other project", token(one, head, claims(aud="other-project"))),
        ("other issuer", token(one, head, claims(iss="https://securetoken.google.com/other-project"))),
        ("no sub", token(one, head, claims(sub=None))),
        ("empty sub", token(one, head, claims(sub=""))),
        ("long sub", token(one, head, claims(sub="x" * 129))),
        ("text for verified", token(one, head, claims(email_verified="true"))),
        ("alg none", b64(json.dumps({"alg": "none", "kid": "k1"}).encode()) + "." + p + "."),
        ("alg HS256", token(one, dict(head, alg="HS256"), claims())),
        ("unknown key", token(stranger, dict(head, kid="k9"), claims())),
        ("other key", token(stranger, head, claims())),
        ("changed payload", h + "." + other + "." + s),
        ("damaged", h + "." + p + "!." + s),
        ("two parts", h + "." + p),
        ("very long", token(one, head, claims(name="y" * 9000))),
    ]
    with open("tokens.txt", "w") as f:
        for name, text in cases:
            f.write(name + "\t" + text + "\n")
