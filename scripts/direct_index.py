"""Target-local reverse edges. All IDs are ordinals in the sorted expectation list."""
from bisect import bisect_left
from collections import defaultdict
from hashlib import sha256
import json
import zlib

from direct_inputs import Case, fields, git, interprets
from direct_plan import FEATURES, TABLE, jobs_for, mappings, modes, needs_compiler, production, request


def build(rows):
    names = sorted(rows)
    ids = {k: i for i, k in enumerate(names)}
    edges, peers = defaultdict(list), defaultdict(list)
    modes, queries, gaps, fallback, uncertain = [], {}, {}, [], []
    for i, key in enumerate(names):
        inputs, peer, interpret, requires, unknown, features, failed = rows[key]
        default = key[:-7] + ".tin"
        # The ordinary entry is implicit. Shared sources need an explicit edge.
        for path in inputs:
            if path != default:
                edges[path].append(i)
        modes.append(str(int(interpret) + 2 * int(default in inputs)))
        if peer:
            peers[str(ids[peer])].append(i)
        if requires:
            gaps[str(i)] = requires
        if features:
            queries[str(i)] = features
        if failed:
            fallback.append(i)
        if unknown:
            uncertain.append(i)
    return dict(names=names, modes="".join(modes), edges=dict(edges), peers=dict(peers),
                requires=gaps, queries=queries, fallback=fallback, uncertain=uncertain)


def unpack(index):
    names = index["names"]
    rows = {}
    for i, name in enumerate(names):
        mode = int(index["modes"][i])
        inputs = [name[:-7] + ".tin"] if mode & 2 else []
        rows[name] = [inputs, "", bool(mode & 1), index["requires"].get(str(i), []),
                      False, index["queries"].get(str(i), {}), False]
    for path, readers in index["edges"].items():
        for i in readers:
            rows[names[i]][0].append(path)
    for peer, readers in index["peers"].items():
        for i in readers:
            rows[names[i]][1] = names[int(peer)]
    for field, col in (("fallback", 6), ("uncertain", 4)):
        for i in index[field]:
            rows[names[i]][col] = True
    return rows


def reconcile(index, candidate, target):
    """Remove deleted cases and update filtered metadata without bootstrapping."""
    previous = unpack(index)
    rows = {}
    for key, case in candidate.cases():
        if key in previous and modes(key, case, target):
            rows[key] = previous[key]
        else:
            rows[key] = [sorted(case.inputs - {key}), case.peer, case.interpret, case.requires,
                         case.uncertain, {}, True]
    return build(rows)


def encode(index):
    return zlib.compress(json.dumps(index, separators=(",", ":"), sort_keys=True).encode(), 6)


def save(root, index):
    data = encode(index)
    token = sha256(data).hexdigest()
    tmp = root / "index.pending"
    tmp.write_bytes(data)
    tmp.replace(root / ("index-" + token))
    return token


def load(root, token):
    if not isinstance(token, str) or len(token) != 64 or not token.isalnum():
        return None
    try:
        data = (root / ("index-" + token)).read_bytes()
        if sha256(data).hexdigest() == token:
            return json.loads(zlib.decompress(data))
    except (OSError, ValueError, zlib.error):
        pass
    return None


def prune(root, records):
    keep = {"index-" + r["index"] for r in records.values() if isinstance(r, dict) and "index" in r}
    for file in root.glob("index-" + "[0-9a-f]" * 64):
        if file.name not in keep and file.is_file():
            file.unlink()


def modified(base, tree):
    data = git("diff-tree", "--no-renames", "-r", "-z", base, tree)
    pairs = iter(data.rstrip(b"\0").split(b"\0"))
    paths = set()
    for change, path in zip(pairs, pairs):
        p = path.decode()
        old_mode, new_mode, _, _, status = change.split()
        if (status != b"M" or old_mode[1:] != new_mode or new_mode == b"120000"
                or p == TABLE or p.endswith((".json", "/interpreter-gaps.txt"))):
            return None  # Structural change. Revalidate ownership, aliases and old/new bindings.
        paths.add(p)
    return paths


class Owners:
    def __init__(self, tree):
        self.content = git("show", tree + ":" + TABLE)

    def data(self, _path):
        return self.content


def queried(index):
    return {index["names"][int(i)]: q for i, q in index["queries"].items()}


def lookup(index, tree, target, delta, owners=None):
    names = index["names"]
    triggers = defaultdict(set)
    refresh = set()
    known = set()
    if owners is None:
        owners = mappings(Owners(tree), only=delta)[0]
    for path in delta:
        if path.endswith(".expect"):
            i = bisect_left(names, path)
            if i < len(names) and names[i] == path:
                triggers[path].add(path)
                known.add(path)
                refresh.add(path)
        if production(path) and path not in owners:
            raise ValueError(f"missing owner for {path}")
        for check in owners.get(path, ()):
            triggers[check].add(path)
            known.add(path)
        for i in index["edges"].get(path, ()):
            triggers[names[i]].add(path)
            known.add(path)
        if path.endswith(".tin"):
            key = path[:-4] + ".expect"
            i = bisect_left(names, key)
            if i < len(names) and names[i] == key and int(index["modes"][i]) & 2:
                triggers[key].add(path)
                known.add(path)
                refresh.add(key)
            if production(path):
                triggers["job:sources"].add(path)
            elif path in known:
                refresh.update(names[j] for j in index["edges"].get(path, ()))
            for j in index["uncertain"]:
                triggers[names[j]].add("unresolved input")
        for job in jobs_for(path, known):
            triggers["job:" + job].add(path)
    for key in list(triggers):
        i = bisect_left(names, key)
        if i < len(names) and names[i] == key:
            for j in index["peers"].get(str(i), ()):
                triggers[names[j]].add(key)
    cases = {}
    for key in triggers:
        if key.startswith("job:"):
            continue
        i = bisect_left(names, key)
        if i == len(names) or names[i] != key:
            raise ValueError(f"unknown case {key}")
        if key in delta:
            meta = fields(git("show", tree + ":" + key))
            interpret = interprets(meta, " ".join(meta["args"]).split())
            requires = tuple(meta["requires"])
        else:
            interpret = bool(int(index["modes"][i]) & 1)
            requires = tuple(index["requires"].get(str(i), ()))
        cases[key] = Case(frozenset(), "", interpret, requires, False)
    result = request(tree, target, cases, triggers)
    if FEATURES in delta:
        result["feature_checks"] = queried(index)
        refresh.update(result["feature_checks"])
        for i in index["queries"]:
            refresh.update(names[j] for j in index["peers"].get(i, ()))
    if refresh:
        if needs_compiler(result):
            result["refresh"] = sorted(refresh)
        else:
            result["reconcile"] = True
    return result
