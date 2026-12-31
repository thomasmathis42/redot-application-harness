"""Tier-0 portion of the edit gate, using the shared differential add-on fixture."""

from pathlib import Path
import stat

# Gate-only types for the Inspector visibility and project path rules (review R1-R3).
GATE_PATHS = """@tool
class_name RAHGatePaths
extends Resource

@export_file var file_path: String = ""
@export_dir var dir_path: String = ""
@export_global_file var global_path: String = ""
@export_file var files: Array[String] = []
"""

GATE_IMPORT_OPTIONS = """		{"name": "mode", "default_value": 0},
		{"name": "detail", "default_value": ""},
		{"name": "locked", "default_value": 1, "usage": PROPERTY_USAGE_DEFAULT | PROPERTY_USAGE_READ_ONLY},
		{"name": "source_file", "default_value": "", "property_hint": PROPERTY_HINT_FILE},
		{"name": "external_file", "default_value": "", "property_hint": PROPERTY_HINT_GLOBAL_FILE},
"""


def nested(levels):
    """resource_create properties for `levels` nested RAHFixtureData, counting the outermost."""
    properties = {"title": "level " + str(levels)}
    for level in range(levels - 1, 0, -1):
        properties = {"title": "level " + str(level), "child": {"new": "RAHFixtureData", "properties": properties}}
    return properties


def run(cfg, tmp: Path) -> list[str]:
    import rah_gates as g
    import rah_reference as reference

    client = None
    problems = []
    expected_import_failure = False
    expected_save_failures = 0
    root = tmp / "tier0"
    data = reference.load_cases()
    case = next(c for c in data["cases"] if c["id"] == "resource-node-load")
    project = reference.fresh_project(data, root / "project")
    reference.prepare_project(data, case, project)
    (project / "gate_paths.gd").write_text(GATE_PATHS, encoding="utf-8")
    importer = project / "addons" / "rah_ct" / "importer.gd"
    source = importer.read_text(encoding="utf-8")
    hook = '\t\t{"name": "fail", "default_value": false},\n'
    visibility = "func _get_option_visibility(_path: String, _option_name: StringName, _options: Dictionary) -> bool:\n\treturn true\n"
    if hook not in source or visibility not in source:
        raise RuntimeError("tier-0 importer fixture changed; update the gate-only options")
    source = source.replace(hook, hook + GATE_IMPORT_OPTIONS).replace(visibility, visibility.replace(
        "return true", "return _option_name != &\"detail\" or int(_options.get(\"mode\", 0)) == 1"))
    importer.write_text(source, encoding="utf-8")

    def require(ok, message):
        if not ok:
            raise g.DifferentialFailure(message)

    def call(name, args=None, error=None):
        reply = client.request("tools/call", {"name": name, "arguments": args or {}}, timeout=900)
        require(not g.protocol_has_path(reply, name == "host_info"), name + " reply contains a machine path")
        result = reply.get("result", {})
        if error:
            require("error" not in reply and result.get("isError") is True
                    and g.protocol_error_code(result) == error,
                    name + " refusal differs: " + error + "; arguments=" + str(args)
                    + "; result=" + str(result)[:1000])
            return g.protocol_error_details(result)
        require("error" not in reply and not result.get("isError"), name + " failed: " + str(result)[:800])
        value = result.get("structuredContent")
        require(isinstance(value, dict), name + " result missing")
        return value

    try:
        client = g.start_client(cfg, project, root / "data", "gate-tier0")
        g.initialize(client)
        workspace = Path(call("host_info")["project"]["path"])
        baseline = g.protocol_snapshot(workspace)
        listing = client.request("tools/list", timeout=900)["result"]["tools"]
        descriptors = {t["name"]: t for t in listing}
        for name in ("property_list", "resource_set_property", "resource_create", "import_set_options"):
            require(name in descriptors, "missing tier-0 descriptor: " + name)
            descriptor = descriptors[name]
            require(descriptor["annotations"]["readOnlyHint"] is (name == "property_list"), name + " annotation differs")
            schema = descriptor["inputSchema"]
            require(all("default" in value for key, value in schema["properties"].items() if key not in schema["required"]), name + " schema defaults missing")
            if name != "property_list":
                require(g.PIPELINE_KEYS <= descriptor["outputSchema"]["properties"].keys(), name + " pipeline schema missing")

        def refused(name, args, error):
            before = g.protocol_snapshot(workspace)
            history = call("transaction_list")
            call(name, args, error)
            require(g.protocol_snapshot(workspace) == before and call("transaction_list") == history,
                    name + " refusal changed files or transaction history")

        def write(name, args):
            before = g.protocol_snapshot(workspace)
            value = call(name, args)
            require(not g.edit_transaction_problems(value, before, g.protocol_snapshot(workspace)),
                    name + " transaction envelope differs")
            return value

        resource = "res://data.tres"
        scene = "res://resources.tscn"
        items = call("property_list", {"resource": resource, "limit": 1000})
        props = {p["name"]: p for p in items["properties"] if p["kind"] == "property"}
        require(props["title"]["value"] == "fixture" and props["dynamic_score"]["value"] == 9,
                "script exports or dynamic properties missing")
        require(props["dynamic_score"]["can_revert"] is True and props["dynamic_score"]["revert_value"] == 5,
                "dynamic revert calculation differs")
        require(props["locked_score"]["read_only"] is True and "hidden_score" not in props,
                "property visibility/read-only differs")
        require(props["tune_count"]["group"] == "Tuning" and props["tune_fine_gain"]["subgroup"] == "Fine",
                "property groups differ")
        require(props["title"]["type"] == "String" and "PROPERTY_USAGE_EDITOR" in props["title"]["usage"],
                "property metadata differs")
        first = call("property_list", {"resource": resource, "limit": 2})
        second = call("property_list", {"resource": resource, "limit": 2, "offset": 2})
        require(first["properties"] + second["properties"] == items["properties"][:4]
                and first["total"] == items["total"], "property paging differs")
        call("property_list", {"scene": scene, "node": "."})
        call("property_list", {"resource": scene, "sub_resource": "Resource_data"})
        for args, error in (({}, "bad_argument"), ({"scene": scene}, "bad_argument"),
                            ({"scene": scene, "node": ".", "resource": resource}, "bad_argument"),
                            ({"resource": resource, "limit": 0}, "bad_argument"),
                            ({"resource": "res://missing.tres"}, "not_found"),
                            ({"resource": resource, "sub_resource": "absent"}, "not_found"),
                            ({"resource": "user://escape.tres"}, "bad_path")):
            refused("property_list", args, error)
        for klass in ("Node", "Shape2D", "AbsentClass", "EditorScript"):
            refused("resource_create", {"path": "res://bad.tres", "class": klass}, "bad_argument")
        refused("resource_create", {"path": resource, "class": "Resource"}, "conflict")
        refused("resource_create", {"path": "res://missing/new.tres", "class": "Resource"}, "not_found")
        refused("resource_create", {"path": "res://bad.png", "class": "Resource"}, "bad_argument")
        refused("resource_create", {"path": "res://bad.tres", "class": "RAHFixtureData", "properties": {"absent": 1}}, "bad_argument")
        for prop, value in (("absent", 1), ("locked_score", 1), ("script", None),
                            ("tune_count", 1.5), ("enabled", 1), ("child", {"new": "Gradient"})):
            refused("resource_set_property", {"path": resource, "property": prop, "value": value}, "bad_argument")
        refused("resource_set_property", {"path": "res://sample.rahdata", "property": "title", "value": "x"}, "unsupported")
        refused("resource_set_property", {"path": scene, "property": "title", "value": "x"}, "unsupported")
        refused("resource_set_property", {"path": resource, "sub_resource": "missing", "property": "title", "value": "x"}, "not_found")
        refused("resource_set_property", {"path": resource, "property": "hidden_score", "value": 1}, "bad_argument")
        refused("resource_create", {"path": "res://bad.tres", "class": "RAHFixtureData", "properties": {"hidden_score": 1}}, "bad_argument")
        write("resource_create", {"path": "res://deep.tres", "class": "RAHFixtureData", "properties": nested(16)})
        refused("resource_create", {"path": "res://deeper.tres", "class": "RAHFixtureData", "properties": nested(17)}, "bad_argument")
        write("resource_create", {"path": "res://gate_paths.tres", "class": "RAHGatePaths"})
        for prop, value, error in (("file_path", "user://escape.txt", "bad_path"), ("file_path", "res://../escape.txt", "bad_path"),
                                   ("dir_path", "user://", "bad_path"), ("global_path", "res://data.tres", "unsupported"),
                                   ("files", ["res://data.tres", "user://escape.txt"], "bad_path")):
            refused("resource_set_property", {"path": "res://gate_paths.tres", "property": prop, "value": value}, error)
        write("resource_set_property", {"path": "res://gate_paths.tres", "property": "file_path", "value": "res://data.tres"})
        write("resource_set_property", {"path": "res://gate_paths.tres", "property": "files", "value": ["res://data.tres", ""]})
        for value, error in (({"new": "Gradient"}, "bad_argument"), ({"new": "Node"}, "bad_argument"),
                             ({"resource": "user://escape.tres"}, "bad_path"),
                             ({"resource": "res://missing.tres"}, "not_found"),
                             ({"new": "RAHFixtureData", "properties": []}, "bad_argument")):
            refused("node_set_property", {"scene": scene, "node": ".", "property": "data", "value": value}, error)
        for args, error in (({"path": resource, "options": {}}, "not_found"),
                            ({"path": "res://sample.rahdata", "options": {"unknown": 1}}, "bad_argument"),
                            ({"path": "res://sample.rahdata", "options": {"count": 1.5}}, "bad_argument"),
                            ({"path": "res://sample.rahdata", "options": {"fail": 1}}, "bad_argument"),
                            ({"path": "res://sample.rahdata", "options": {}, "importer": "missing"}, "bad_argument"),
                            ({"path": "res://sample.rahdata", "options": {"detail": "hidden"}}, "bad_argument"),
                            ({"path": "res://sample.rahdata", "options": {"locked": 2}}, "bad_argument"),
                            ({"path": "res://sample.rahdata", "options": {"source_file": "user://escape.txt"}}, "bad_path"),
                            ({"path": "res://sample.rahdata", "options": {"source_file": "res://../escape.txt"}}, "bad_path"),
                            ({"path": "res://sample.rahdata", "options": {"external_file": "res://data.tres"}}, "unsupported")):
            refused("import_set_options", args, error)

        saved = (workspace / "data.tres").read_bytes()
        value = write("resource_set_property", {"path": resource, "property": "title", "value": "unsaved", "save": False})
        require(value["transaction"] is None and (workspace / "data.tres").read_bytes() == saved,
                "save=false wrote resource bytes")
        require(next(p for p in call("property_list", {"resource": resource})["properties"] if p["name"] == "title")["value"] == "unsaved",
                "save=false lost cached edit")
        write("editor_undo", {"scene": scene, "resource": resource, "save": False})
        created = write("resource_create", {"path": "res://created.tres", "class": "RAHFixtureData", "properties": {
            "title": "created", "child": {"new": "RAHFixtureData", "properties": {"title": "nested"}}}})
        require(str(created.get("uid", "")).startswith("uid://"), "new resource uid missing")
        write("resource_create", {"path": "res://created.tres", "class": "RAHFixtureData", "overwrite": True})
        locked = workspace / "created.tres"
        locked.chmod(stat.S_IREAD)
        try:
            refused("resource_set_property", {"path": "res://created.tres", "property": "title", "value": "locked"}, "save_failed")
            expected_save_failures += 1
        finally:
            locked.chmod(stat.S_IREAD | stat.S_IWRITE)
        write("editor_undo", {"scene": scene, "resource": "res://created.tres", "save": False})
        write("resource_set_property", {"path": resource, "property": "child", "value": {"resource": "res://created.tres"}})
        write("resource_set_property", {"path": resource, "property": "child", "value": None})
        write("resource_set_property", {"path": scene, "sub_resource": "Resource_data", "property": "title", "value": "scene"})
        write("editor_undo", {"scene": scene})
        write("editor_redo", {"scene": scene})
        imported = write("import_set_options", {"path": "res://sample.rahdata", "options": {"count": 10}})
        require(imported["options"]["count"] == 10 and imported["options"]["title"] == "imported",
                "import options did not merge")
        shown = write("import_set_options", {"path": "res://sample.rahdata", "options": {"mode": 1, "detail": "shown", "source_file": "res://data.tres"}})
        require(shown["options"]["detail"] == "shown", "option made visible by the same call was refused or lost")
        require(call("resource_read", {"path": "res://sample.rahdata"})["properties"]["tune_count"] == 10,
                "add-on importer output differs")
        metadata = workspace / "sample.rahdata.import"
        metadata.chmod(stat.S_IREAD)
        try:
            refused("import_set_options", {"path": "res://sample.rahdata", "options": {"count": 11}}, "import_failed")
            expected_save_failures += 1
        finally:
            metadata.chmod(stat.S_IREAD | stat.S_IWRITE)
        write("node_set_property", {"scene": scene, "node": ".", "property": "any_resource", "value": {"resource": "res://sample.rahdata"}})
        refused("import_set_options", {"path": "res://sample.rahdata", "options": {"fail": True}, "importer": "rah.fixture.alt"}, "import_failed")
        expected_import_failure = True
        changed_importer = write("import_set_options", {"path": "res://sample.rahdata", "options": {"title": "alternate"}, "importer": "rah.fixture.alt"})
        require(scene in changed_importer["dependents_checked"], "import sidecar missed dependent scene validation")
        write("transaction_revert", {"to": 0})
        require(g.protocol_snapshot(workspace) == baseline, "tier-0 exact revert differs")
        require(call("resource_read", {"path": "res://sample.rahdata"})["properties"]["tune_count"] == 4,
                "imported cache remained stale after revert")
        require(next(p for p in call("property_list", {"resource": resource})["properties"] if p["name"] == "title")["value"] == "fixture",
                "resource cache remained stale after revert")
    except g.DifferentialFailure as error:
        problems.append("tier-0: " + str(error))
    except Exception:
        problems.append("tier-0: inconclusive execution failure")
    finally:
        if client is not None:
            try:
                if client.close() != 0:
                    problems.append("tier-0 launcher shutdown failed")
                diagnostics = []
                for file in (root / "data").glob("workspaces/*/*/logs/*"):
                    if file.is_file():
                        diagnostics.extend(reference.diagnostic_lines(file.read_text(encoding="utf-8", errors="replace")))
                if expected_save_failures:
                    expected = "ERROR: Safe save failed. This may be a permissions problem, but also may happen because you are running a paranoid antivirus. If this is the case, please switch to Windows Defender or disable the 'safe save' option in editor settings. This makes it work, but increases the risk of file corruption in a crash."
                    require(diagnostics.count(expected) == expected_save_failures, "expected safe-save failure diagnostic missing or repeated")
                    for _ in range(expected_save_failures):
                        diagnostics.remove(expected)
                if expected_import_failure:
                    expected = reference.diagnostic_lines("ERROR: Error importing 'res://sample.rahdata'.")[0]
                    require(diagnostics.count(expected) == 1, "expected importer failure diagnostic missing or repeated")
                    diagnostics.remove(expected)
                if diagnostics:
                    problems.append("tier-0 unexpected diagnostics: " + " | ".join(diagnostics[:3]))
            except Exception:
                problems.append("tier-0 shutdown check failed")
    return problems
