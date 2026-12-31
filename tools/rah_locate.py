"""List plausible writers of mismatched properties by reading GDScript as text.

Sites are leads. Nothing here runs project code, and results
hold only script paths, function names, line numbers and fixed reasons.
"""

from __future__ import annotations

import hashlib
import os
from pathlib import Path
import posixpath
import re
from types import SimpleNamespace

import rah_run

MAX_SITES = 3
MAX_ENTRIES = 20000
MAX_FILES = 2000
MAX_FILE = 512 << 10
MAX_TOTAL = 8 << 20
MAX_LINE = 2000
MAX_NODES = 5000
MAX_DEPTH = 8

DIRECT = "possible writer on this node"
GUESSED = "ambiguous: script chosen by name or declaration"
NAMED = "ambiguous: receiver matches this node by name only"
UNRESOLVED = "ambiguous: receiver was not resolved to a node"
NESTED = "ambiguous: writer in the nested object's class, instance not resolved"
INITIAL = "initial value only, no later writer found"

VELOCITY = ("velocity", "linear_velocity")
TRANSFORM = ("transform", "global_transform")
RELATED = {"position": ("global_position", *TRANSFORM, *VELOCITY),
           "global_position": ("position", *TRANSFORM, *VELOCITY),
           "rotation": ("rotation_degrees", "global_rotation", *TRANSFORM, "angular_velocity"),
           "rotation_degrees": ("rotation", "global_rotation", *TRANSFORM, "angular_velocity")}
# UI nodes rarely have scripts, so unresolved receivers are still useful leads.
UI = {"text", "value", "visible", "disabled", "modulate", "texture"}
EFFECTS = {"hide": ("visible", "false"), "show": ("visible", "true"),
           **{name: (name.removeprefix("set_"), None) for name in
              ("set_visible", "set_text", "set_value", "set_position", "set_global_position", "set_rotation")},
           **dict.fromkeys(("append_text", "add_text"), ("text", None)),
           **dict.fromkeys(("translate", "global_translate", "move_and_collide", "move_local_x", "move_local_y"),
                           ("position", None)),
           **dict.fromkeys(("look_at", "rotate", "rotate_x", "rotate_y", "rotate_z"), ("rotation", None))}
MUTATORS = ("append", "append_array", "push_back", "push_front", "insert", "erase", "clear", "remove_at", "pop_at",
            "pop_back", "pop_front", "resize", "merge", "fill", "assign", "sort", "sort_custom", "shuffle", "reverse")

NAME = r"[A-Za-z_]\w*"
ARGS = r"\([^()]*\)"
INDEX = r"\[(?:[^\[\]]|\[[^\[\]]*\])*\]"
REF = (rf'(?:self\.)?get_node(?:_or_null)?\(\s*[&^]?"[^"\n]+"\s*\)|\$"[^"\n]+"'
       rf'|\$/?%?{NAME}(?:/%?{NAME})*|%{NAME}|%"[^"\n]+"')
CHAIN = rf"(?:{REF}|{NAME}(?:{ARGS})?)(?:\.{NAME}(?:{ARGS})?|{INDEX})*"
METHODS = "|".join((*EFFECTS, *MUTATORS))
START = r'(?<![\w.$%"/])'
WRITE = re.compile(rf"(?:^|[:;])\s*({CHAIN})\s*(\*\*=|<<=|>>=|[-+*/%&|^]=|=)(?!=)")
HINT = re.compile(rf"\b(?:{METHODS}|set|set_deferred|set_indexed|tween_property)\(")
ACTION = re.compile(r'\.is_action_(?:just_)?pressed\(\s*&?"([\w.-]+)"')
CALL = re.compile(rf"{START}(?:({CHAIN})\.)?({METHODS})\(")
SET = re.compile(rf'{START}(?:({CHAIN})\.)?set(?:_deferred|_indexed)?\(\s*[&^]?"([\w/:]+)"\s*,')
TWEEN = re.compile(rf'\btween_property\(\s*({CHAIN})\s*,\s*[&^]?"([\w/:]+)"')
PARTS = re.compile(rf"({NAME})({ARGS})?|({INDEX})")
NODE_VALUE = rf"\s*({REF})(?:\s+as\s+[\w.]+)?\s*"
ANNOTATION = r"(?:@\w+(?:\([^()]*\))?\s*)*"
FUNC = re.compile(rf"\s*{ANNOTATION}(?:static\s+)?func\s+({NAME})\s*\(")
VAR = re.compile(rf"\s*{ANNOTATION}(?:static\s+)?(?:var|const)\s+({NAME})(.*)")
FOR = re.compile(rf"\s*for\s+({NAME})[^\[]*?\sin\s+(\[.*\])?")
ACCESSOR = re.compile(r"\s+(set|get)\b\s*(?:\(\s*(\w+)\s*\))?\s*:")
HEADER = re.compile(rf'{ANNOTATION}(?:class_name\s+({NAME}))?[\s,]*(?:extends\s+("[^"]+"|{NAME}))?')
TOKENS = re.compile(r'"""[\s\S]*?(?:"""|\Z)|\'\'\'[\s\S]*?(?:\'\'\'|\Z)'
                    r'|"(?:\\.|[^"\\\n])*"|\'(?:\\.|[^\'\\\n])*\'|#[^\n]*')
PLAIN = re.compile(r'[^=()\[\]{}"\\\n]*')  # String contents that cannot look like code.
FIELD = re.compile(r'(\w+)=(?:ExtResource\(\s*"?([^")]+)"?\s*\)|"((?:\\.|[^"\\])*)")')


def _load(project):
    """Read bounded project text behind the runner's link guard."""
    root = Path(project).resolve(strict=True)
    files, uids, entries, total, complete = {}, {}, 0, 0, True
    scanned = 0

    def refuse(error):
        raise error

    for folder, dirs, names in os.walk(root, onerror=refuse):
        entries += len(dirs) + len(names)
        if entries > MAX_ENTRIES:
            return files, uids, False
        skip = rah_run.copy_filter(folder, dirs + names) | {".godot"}
        # Read add-ons last so that a large one cannot use up the budget first.
        dirs[:] = sorted((d for d in dirs if d not in skip), key=lambda d: (d == "addons", d))
        if ".gdignore" in names:
            dirs.clear()
            continue
        for name in sorted(names):
            path = Path(folder, name)
            res = "res://" + path.relative_to(root).as_posix()
            if not (res == "res://project.godot" or name.endswith((".gd", ".tscn", ".gd.uid"))) or not path.is_file():
                continue
            scanned += 1
            if scanned > MAX_FILES or total >= MAX_TOTAL:
                return files, uids, False
            with path.open("rb") as stream:
                raw = stream.read(min(MAX_FILE, MAX_TOTAL - total) + 1)
            total += len(raw)
            if total > MAX_TOTAL:
                return files, uids, False
            if len(raw) > MAX_FILE:
                complete = False
                continue
            text = raw.decode("utf-8-sig", "replace").replace("\r\n", "\n")
            if name.endswith(".uid"):
                uids[text.strip()] = res.removesuffix(".uid")
                continue
            files[res] = text
            uid = re.match(r'\[gd_scene[^\n]*\buid="([^"]+)"', text)
            if uid:
                uids[uid[1]] = res
    return files, uids, complete


def _blank(match):
    """Hide comments and code-like strings, keeping every column and line in place."""
    token = match[0]
    if token[0] == "#":
        return " " * len(token)
    body = token[1:-1]
    return '"' + (body if PLAIN.fullmatch(body) else re.sub(r"[^\n]", " ", body)) + '"'


def _segments(chain):
    """Split a.b[0].c() into names. A leading node reference becomes "$path"."""
    head, parts = re.match(REF, chain), []
    if head:
        quoted = re.search(r'"([^"]+)"', head[0])
        path = quoted[1] if quoted else head[0].lstrip("$")
        parts.append("$" + ("%" if quoted and head[0][0] == "%" else "") + path)
        chain = chain[head.end():]
    parts += ["[]" if index else name + ("()" if args else "") for name, args, index in PARTS.findall(chain)]
    if parts[:1] == ["self"]:
        del parts[0]
    if parts[:1] == ["get_parent()"]:
        parts[0] = "$.."
    return parts


def _parse(path, text):
    """Collect writes, declarations and node aliases. Skip inner classes: their members are not the node's."""
    script = SimpleNamespace(path=path, writes=[], actions=[], aliases={}, declared={}, types={}, base=None, name=None)
    raw = text.split("\n")
    func, names, member, inner, signature, stack = None, set(), None, False, False, []
    for number, line in enumerate(TOKENS.sub(_blank, text).split("\n"), 1):
        if len(line) > MAX_LINE:
            continue
        opening = FUNC.match(line)
        if opening and not line[0].isspace():
            stack.clear()  # Recover from source that this scanner could not balance.
        nested = bool(stack)
        in_data = nested and stack[-1] != "("  # {hp = 1} is a key, while a lambda in a call can write.
        if not nested and line[:1].strip():
            func, names, member, inner = None, set(), None, line.startswith("class ")
            header = HEADER.match(line)
            script.name, script.base = header[1] or script.name, header[2] or script.base
        if nested:
            opening = None
        if opening:
            func, names, signature = opening[1], set(), True
        closed = None
        for mark in re.finditer(r"[()\[\]{}]", line):
            if mark[0] in "([{":
                stack.append(mark[0])
            elif stack:
                stack.pop()
                if not stack and closed is None:
                    closed = mark.end()
        start = 0
        if signature:
            parameters = line[opening.end() - 1 if opening else 0:closed]
            names.update(re.findall(rf"(?:^|[(,])\s*({NAME})", parameters))
            if closed is None:
                continue
            signature, start = False, closed
        if in_data or inner:
            continue
        code = line[start:]
        declaration = VAR.match(code)
        if declaration:
            name, tail = declaration.groups()
            if func is None:
                script.declared[name], script.types[name], member = number, tail, name
            else:
                names.add(name)
            node = re.fullmatch(rf"\s*(?::\s*[\w.]+)?\s*:?={NODE_VALUE}", tail)
            if node:
                script.aliases.setdefault((func, name), set()).add(_segments(node[1])[0])
        accessor = member and (func is None or func.startswith(member + ".")) and ACCESSOR.match(line)
        if accessor:
            func, names = f"{member}.{accessor[1]}", {accessor[2]}
        if func is None:
            continue
        for action in ACTION.findall(code):
            script.actions.append((action, func, number))
        loop = FOR.match(code)
        if loop:
            names.add(loop[1])
            script.aliases[func, loop[1]] = {_segments(ref[0])[0] for ref in re.finditer(REF, loop[2] or "")}
        found = []
        for match in WRITE.finditer(code) if "=" in code else ():
            segments = _segments(match[1])
            value = raw[number - 1][start + match.end():start + len(code.rstrip())].strip()
            found.append((match[1], segments, value if match[2] == "=" else None))
            node = re.fullmatch(NODE_VALUE, code[match.end():])
            if node and match[2] == "=" and len(segments) == 1:
                key = func if segments[0] in names else None, segments[0]
                script.aliases.setdefault(key, set()).add(_segments(node[1])[0])
        if HINT.search(code):
            for match in CALL.finditer(code):
                chain = match[1] or ""
                effect, value = EFFECTS.get(match[2], (None, None))
                if effect or chain:
                    found.append((chain, _segments(chain) + ([effect] if effect else []), value))
            for match in (*SET.finditer(code), *TWEEN.finditer(code)):
                found.append((match[1] or "", _segments(match[1] or "") + match[2].split(":"), None))
        for chain, segments, value in found:
            if segments:
                local = bool(chain) and not re.match(r"self\b", chain) and segments[0] in names
                script.writes.append(SimpleNamespace(line=number, function=func, segments=segments,
                                                     value=value, local=local))
    return script


def _scene(text, files, uids):
    """Return (parent, name, instanced scene, script) rows. A script of False means not set here."""
    resources, rows, node = {}, [], None
    for line in text.split("\n"):
        if line.startswith("["):
            node = None
            fields = {key: ext or quoted for key, ext, quoted in FIELD.findall(line[:MAX_LINE])}
            if line.startswith("[ext_resource"):
                path = fields.get("path")
                resources[fields.get("id")] = path if path in files else uids.get(fields.get("uid"))
            elif line.startswith("[node") and len(rows) < MAX_NODES:
                node = [fields.get("parent"), fields.get("name", ""), resources.get(fields.get("instance")), False]
                rows.append(node)
        elif node and line.startswith("script = "):
            value = re.match(r'script = ExtResource\(\s*"?([^")]+)"?\s*\)', line)
            node[3] = resources.get(value[1]) if value else None
    return rows


def _simple(name):
    return re.sub(r"[\W_]|\d+$", "", name).lower()


def _points(owners, ref, node):
    """Whether a node reference made by one of these owners can mean this node."""
    if "%" in ref:
        return node.endswith("/" + ref.rsplit("%", 1)[1])
    ref = posixpath.normpath(ref)
    if ref.startswith("/"):
        return ref == node
    if ref.startswith(".."):
        return any(posixpath.normpath(f"{owner}/{ref}") == node for owner in owners)
    return node.endswith("/" + ref) and node[:-len(ref) - 1] in owners


def source_key(files):
    """Identify the exact project text used to locate writers, without storing source."""
    digest = hashlib.sha256()
    for path, text in sorted(files.items()):
        digest.update(path.encode("utf8") + b"\0" + hashlib.sha256(text.encode("utf8")).digest())
    return digest.hexdigest()


class _Index:
    """Scene paths found on disk or by discovery only select already loaded text."""

    def __init__(self, project, discovered):
        files, uids, self.complete = _load(project)
        self.source_key = source_key(files)
        self.scripts = {path: _parse(path, text) for path, text in files.items() if path.endswith(".gd")}
        self.classes = {script.name: path for path, script in self.scripts.items() if script.name}
        self.scenes = {path: _scene(text, files, uids) for path, text in files.items() if path.endswith(".tscn")}
        self.nodes, self.budget = {}, MAX_NODES
        config = files.get("res://project.godot", "")
        main = re.search(r'^run/main_scene="([^"]+)"', config, re.M)
        main = uids.get(main[1], main[1]) if main else None
        rows = self.scenes.get(main)
        self.root = "/root/" + (rows[0][1] if rows else "@scene")
        self._expand(main, self.root)
        autoloads = re.search(r"^\[autoload\][^\n]*\n(.*?)(?=^\[|\Z)", config, re.M | re.S)
        for name, path in re.findall(r'^(\w+)="\*?([^"]+)"', autoloads[1], re.M) if autoloads else ():
            path = uids.get(path, path)
            self.nodes["/root/" + name] = path
            self._expand(path, "/root/" + name)
        for node, path in discovered.items():
            if isinstance(node, str) and isinstance(path, str):
                self.nodes[self.absolute(node)] = path
        self.owners, self.names, self.cache, self.handlers = {}, {}, {}, {}
        for node, path in self.nodes.items():
            for script in self.chain(path):
                self.owners.setdefault(script, set()).add(node)
        for script in self.scripts.values():
            if script.path in self.owners:
                for action, func, line in script.actions:
                    site = dict(action=action, script=script.path, function=func, line=line)
                    # Multiple handlers make the link ambiguous.
                    self.handlers[action] = None if action in self.handlers else site
            for write in script.writes:
                for i, name in enumerate(write.segments):
                    self.names.setdefault(name, []).append((script, write, i))

    def _expand(self, scene, at, depth=0):
        for parent, name, instance, script in self.scenes.get(scene, ()):
            self.budget -= 1
            if self.budget < 0 or depth > MAX_DEPTH:
                return
            node = at if parent is None else posixpath.normpath(f"{at}/{parent}/{name}")
            self.nodes.setdefault(node, None)
            if instance:
                self._expand(instance, node, depth + 1)
            if script is not False:
                self.nodes[node] = script

    def absolute(self, node):
        return posixpath.normpath(node if node.startswith("/") else f"{self.root}/{node}")

    def chain(self, path):
        """A script and the project scripts it extends."""
        found = []
        while path in self.scripts and path not in found and len(found) < MAX_DEPTH:
            found.append(path)
            base = self.scripts[path].base or ""
            path = base.strip('"') if base.startswith('"') else self.classes.get(base)
        return found

    def _types(self, script, name, depth=0):
        """Project scripts named in the declaration of an object property."""
        tail = script.types.get(name, "")
        found = set(re.findall(r'"(res://[^"]+\.gd)"', tail))
        for word in re.findall(NAME, tail):
            if word in self.classes:
                found.add(self.classes[word])
            elif word != name and word in script.types and depth < 2:
                found |= self._types(script, word, depth + 1)
        return found

    def _relate(self, script, write, receiver, target):
        """Return (rank, reason) for a write through this receiver, or None if it is another object."""
        if not receiver:
            if write.local:
                return None
            if script.path in target.own:
                return 0, DIRECT
            return (2, GUESSED) if script.path in target.guessed else None
        head = receiver[0]
        if len(receiver) == 1:
            key = write.function if write.local else None, head
            refs = [head] if head.startswith("$") else script.aliases.get(key, ())
            if refs:
                owners = self.owners.get(script.path, ())
                if any(_points(owners, ref[1:], target.node) for ref in refs):
                    return 0, DIRECT
                tails = {_simple(ref.rsplit("/", 1)[-1]) for ref in refs}
                return (2, NAMED) if not owners and target.label in tails else None
            if target.node == "/root/" + head and not write.local:
                return 0, DIRECT
        if target.label and _simple(receiver[-1]) == target.label:
            return 2, NAMED
        return (3, UNRESOLVED) if target.custom or target.prop in UI else None

    def search(self, node, props):
        """Return every candidate site for one property, unsorted."""
        if (node, props) in self.cache:
            return self.cache[node, props]
        own, guessed, label = self.chain(self.nodes.get(node)), [], _simple(node.rsplit("/", 1)[-1])
        if node not in self.nodes:
            # Spawned nodes are not in the scene files. Guess by name, then by a rare declaration.
            guessed = [path for path, script in self.scripts.items() if label and label in
                       (_simple(posixpath.basename(path).removesuffix(".gd")), _simple(script.name or ""))]
            if not guessed:
                guessed = [path for path, script in self.scripts.items() if props[0] in script.declared]
                guessed = guessed if len(guessed) <= MAX_SITES else []
        target = SimpleNamespace(node=node, prop=props[0], own=own, guessed=guessed, label=label,
                                 custom=any(props[0] in self.scripts[path].declared for path in own or guessed))
        sites = {}

        def add(script, line, function, rank, reason, value=None, name=props[0]):
            old = sites.get((script, line))
            if old is None or rank < old.rank:
                sites[script, line] = SimpleNamespace(script=script, line=line, function=function, rank=rank,
                                                      reason=reason, value=value, name=name)

        def same_part(rest, wanted):
            return all(a in (b, "[]") for a, b in zip(rest, wanted))

        for name in (props[0], *RELATED.get(props[0], ())):
            for script, write, i in self.names.get(name, ()):
                if name not in TRANSFORM and not same_part(write.segments[i + 1:], props[1:]):
                    continue
                relation = self._relate(script, write, write.segments[:i], target)
                if relation:
                    rank, reason = relation
                    if name != props[0]:
                        rank, reason = max(rank, 1), f"{reason}, through {name}"
                    add(script.path, write.line, write.function, rank, reason,
                        write.value if name == props[0] else None, name)
        if len(props) > 1:
            types = {base for path in own or guessed for found in self._types(self.scripts[path], props[0])
                     for base in self.chain(found)}
            for script, write, i in self.names.get(props[1], ()):
                if i == 0 and not write.local and script.path in types and same_part(write.segments[1:], props[2:]):
                    add(script.path, write.line, write.function, 1, NESTED, write.value)
        if not sites:
            for path in own:
                if props[0] in self.scripts[path].declared:
                    add(path, self.scripts[path].declared[props[0]], None, 0, INITIAL)
        self.cache[node, props] = list(sites.values())
        return self.cache[node, props]


def _target(finding):
    """Split the probe path of a value mismatch as the player does, or return None."""
    kind, path = finding.get("kind"), finding.get("path")
    if (kind not in ("expectation_failed", "probe_divergence", "combined_motion", "paused_input")
            or finding.get("reason", "mismatch") != "mismatch" or not isinstance(path, str)):
        return None
    if ":" not in path:  # Autoload.property is short for /root/Autoload:property.
        node, _, rest = path.partition(".")
        path = f"/root/{node}:{rest.replace('.', ':')}"
    node, *props = path.split(":")
    return (node, tuple(props)) if node and all(props) else None


def _assigns(value, actual):
    """Whether the assigned source text is exactly the sampled scalar."""
    if not value:
        return False
    if actual is None or isinstance(actual, bool):
        return value == ("null" if actual is None else str(actual).lower())
    if isinstance(actual, str):
        return value[0] in "\"'" and value[1:-1] == actual
    try:
        return float(value) == actual
    except (ValueError, TypeError):
        return False


def _handler(plan, finding, handlers, rate):
    """Use only the most recent press up to the observation, never later input."""
    at = finding.get("t")
    if finding["kind"] == "expectation_failed" and "index" in finding and "expect" in plan:
        at = plan["expect"][finding["index"]]["at"]
    frame = finding.get("frame")
    timed = rate and frame is not None
    if not timed and at is None:
        return None
    for event in reversed(plan.get("timeline", [])):
        if "tick" in event:
            prior = event["tick"] < frame if timed else rate and event["tick"] / rate <= at
        else:
            prior = rah_run.player_frame(event["t"], rate) < frame if timed else event["t"] <= at
        if prior and event.get("pressed", True) and "action" in event:
            return handlers.get(event["action"])
    return None


def locate(project: Path, cases: list[dict], scripts: dict, *, provenance=None) -> dict:
    """Map (case name, finding index) to ranked writers and an optional input handler.

    scripts is the node to script mapping of discovery and may be empty: scene
    files and names fill the gaps. A function of None marks a declaration. This
    is advisory, so an unreadable or linked project gives no sites, not an error.
    """
    wanted = {(case["name"], i): (finding, target) for case in cases
              for i, finding in enumerate(case["findings"]) if (target := _target(finding))}
    if not wanted:
        return {}
    try:
        index = _Index(project, scripts if isinstance(scripts, dict) else {})
    except (OSError, ValueError):
        return {}
    if provenance is not None:
        provenance["source_key"] = index.source_key
    located = {}
    by_name = {case["name"]: case for case in cases}
    for key, (finding, (node, props)) in wanted.items():
        actual, motion = finding.get("actual"), finding["kind"] == "combined_motion"

        def order(site):
            return (site.rank - 2 * (motion and site.rank < 2 and site.name in VELOCITY),
                    not (not motion and _assigns(site.value, actual)),
                    site.function in ("_init", "_enter_tree", "_ready"), site.script, site.line)

        rows = []
        for site in sorted(index.search(index.absolute(node), props), key=order)[:MAX_SITES]:
            reason = site.reason
            if not motion and _assigns(site.value, actual):
                reason += ", assigns the sampled value"
            if not index.complete:
                reason += ", search limit reached"
            rows.append(dict(script=site.script, function=site.function, line=site.line, reason=reason))
        case = by_name[key[0]]
        if index.complete and (handler := _handler(case.get("replay", {}), finding, index.handlers, case.get("physics_fps"))):
            rows.append(handler)
        if rows:
            located[key] = rows
    return located
