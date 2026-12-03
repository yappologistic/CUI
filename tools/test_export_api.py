#!/usr/bin/env python3
"""Tests tools/export_api.py: runs it twice (the output must not change), checks the
format docs/api-json.md describes, and compares entries with the headers.

    python3 tools/test_export_api.py
"""
import json
import os
import re
import subprocess
import sys
import tempfile

HERE = os.path.dirname(os.path.abspath(__file__))
ROOT = os.path.dirname(HERE)
failures = 0


def check(name, ok, detail=""):
    global failures
    print("%s: %s" % ("ok" if ok else "FAIL", name))
    if not ok:
        failures += 1
        if detail: print("  " + str(detail)[:2000])


def read(rel):
    with open(os.path.join(ROOT, rel), encoding="utf-8") as f:
        return f.read()


def export(path, seed):
    env = dict(os.environ, PYTHONHASHSEED=seed)
    subprocess.run([sys.executable, "-I", os.path.join(HERE, "export_api.py"), "-o", path], env=env, check=True)
    with open(path, "rb") as f:
        return f.read()


def main():
    with tempfile.TemporaryDirectory() as tmp:
        a = export(os.path.join(tmp, "a.json"), "1")
        b = export(os.path.join(tmp, "b.json"), "2")
    check("two runs write the same bytes", a == b)
    check("UTF-8 with a trailing newline", a.endswith(b"\n") and not a.endswith(b"\n\n") and b"\r" not in a)
    api = json.loads(a.decode("utf-8"))

    # the envelope
    keys = {"schema_version", "cui_version", "headers", "categories", "pages", "calls", "functions",
            "opts_structs", "data_structs", "enums", "unnamed_enums", "colors", "icons"}
    check("top-level keys", set(api) == keys, sorted(set(api) ^ keys))
    check("schema_version is 1", api["schema_version"] == 1)
    cmake = re.search(r"project\(cui\s+VERSION\s+([\d.]+)", read("CMakeLists.txt")).group(1)
    header = re.search(r'#define CUI_VERSION_STRING "([^"]+)"', read("include/cui/cui.h")).group(1)
    check("cui_version is the CMakeLists.txt and cui.h version", api["cui_version"] == cmake == header,
          (api["cui_version"], cmake, header))

    # every public function and macro, found here with a plain search
    headers = ["include/cui/cui.h", "include/cui/cui_app.h", "include/cui/cui_render.h"]
    flat = {h: re.sub(r"//[^\n]*", "", re.sub(r"/\*.*?\*/", " ", read(h), flags=re.S)) for h in headers}
    declared = [n for h in headers for n in re.findall(r"^CUI_API\b[^;(]*?\b(cui_\w+)\s*\(", flat[h], re.M)]
    macros = [n for h in headers for n in re.findall(r"^\s*#\s*define\s+(cui_\w+)\(", read(h), re.M)]
    check("every CUI_API function is in functions", set(declared) == set(api["functions"]),
          sorted(set(declared) ^ set(api["functions"])))
    check("every cui_ macro is a call", set(macros) <= set(api["calls"]), sorted(set(macros) - set(api["calls"])))

    # the shape of every entry
    cats = {c["id"] for c in api["categories"]}
    bad = []
    for name, c in api["calls"].items():
        if not (c["symbols"] and all(s in api["functions"] for s in c["symbols"])): bad.append((name, "symbols"))
        if c["opts_struct"] is not None and c["opts_struct"] not in api["opts_structs"]: bad.append((name, "opts_struct"))
        if c["page"] is not None and c["page"] not in api["pages"]: bad.append((name, "page"))
        if c["category"] is not None and c["category"] not in cats: bad.append((name, "category"))
        if c["end"] is not None and c["end"] not in api["functions"]: bad.append((name, "end"))
        if c["block"] != (len(c["symbols"]) == 2): bad.append((name, "block"))
        if not all(set(p) == {"name", "type"} and p["name"] and p["type"] for p in c["params"]): bad.append((name, "params"))
        if not isinstance(c["returns"], str) or not c["returns"] or not isinstance(c["doc"], str): bad.append((name, "returns/doc"))
    for name, f in api["functions"].items():
        if not all(set(p) == {"name", "type"} and p["name"] and p["type"] for p in f["params"]): bad.append((name, "params"))
    for group in ("opts_structs", "data_structs"):
        for name, s in api[group].items():
            if not all(set(f) == {"name", "type", "default", "doc"} for f in s["fields"]): bad.append((name, "fields"))
    for name, e in api["enums"].items():
        if not e["values"] or any(not isinstance(v["value"], int) for v in e["values"]): bad.append((name, "values"))
    for e in api["unnamed_enums"]:
        if not e["values"] or any(not isinstance(v["value"], int) for v in e["values"]): bad.append(("unnamed", "values"))
    check("every entry has its keys, and names that resolve", not bad, bad[:20])
    check("options structs and data structs do not overlap", not set(api["opts_structs"]) & set(api["data_structs"]))

    # known entries
    button = api["calls"].get("cui_button", {})
    check("cui_button calls cui_button_ex with cui_button_opts",
          button.get("symbols") == ["cui_button_ex"] and button.get("opts_struct") == "cui_button_opts"
          and button.get("returns") == "bool" and button.get("block") is False
          and button.get("params") == [{"name": "ui", "type": "cui_ctx *"}, {"name": "label", "type": "const char *"}]
          and button.get("page") == "button" and button.get("category") == "actions", button)
    check("cui_button_ex is a function, not a call", "cui_button_ex" not in api["calls"]
          and api["functions"]["cui_button_ex"]["params"][-1] == {"name": "opts", "type": "const cui_button_opts *"})
    fields = {f["name"]: f for f in api["opts_structs"].get("cui_button_opts", {}).get("fields", [])}
    check("cui_button_opts fields", {"variant", "size", "icon", "disabled", "loading", "width"} <= set(fields)
          and "_" not in fields and fields["variant"]["type"] == "cui_button_variant"
          and fields["icon"]["type"] == "const char *", sorted(fields))
    dialog = api["calls"].get("cui_dialog", {})
    check("cui_dialog is a block of cui_dialog_begin and cui_dialog_end",
          dialog.get("block") is True and dialog.get("symbols") == ["cui_dialog_begin", "cui_dialog_end"]
          and dialog.get("opts_struct") == "cui_dialog_opts" and [p["name"] for p in dialog.get("params", [])] == ["ui", "title", "open"])
    check("cui_dialog_begin is closed by cui_dialog_end", api["calls"].get("cui_dialog_begin", {}).get("end") == "cui_dialog_end")
    check("cui_row is a block with cui_box options", api["calls"].get("cui_row", {}).get("symbols") == ["cui_row_begin", "cui_box_end"]
          and api["calls"]["cui_row"]["opts_struct"] == "cui_box")
    check("cui_prop_vec3 leaves out the count its macro passes",
          [p["name"] for p in api["calls"].get("cui_prop_vec3", {}).get("params", [])] == ["ui", "label", "value"])
    check("multi-page text and text-field widgets link to their pages",
          all(api["calls"].get(n, {}).get("page") == "text" and api["calls"][n]["category"] == "basics"
              for n in ("cui_heading", "cui_secondary", "cui_link", "cui_textf"))
          and all(api["calls"].get(n, {}).get("page") == "text-field" and api["calls"][n]["category"] == "inputs"
                  for n in ("cui_input", "cui_search")),
          {n: (api["calls"].get(n, {}).get("page"), api["calls"].get(n, {}).get("category"))
           for n in ("cui_heading", "cui_secondary", "cui_link", "cui_textf", "cui_input", "cui_search")})
    check("property inspector and begin-only block widgets link to their pages",
          all(api["calls"].get(n, {}).get("page") == "property-inspector"
              for n in ("cui_inspector", "cui_inspector_begin", "cui_prop_int", "cui_prop_vec2", "cui_prop_vec3", "cui_prop_vec4"))
          and api["calls"].get("cui_accordion_begin", {}).get("page") == "accordion"
          and api["calls"].get("cui_tree_begin", {}).get("page") == "list-and-tree",
          {n: api["calls"].get(n, {}).get("page")
           for n in ("cui_inspector", "cui_inspector_begin", "cui_prop_int", "cui_prop_vec2", "cui_prop_vec3", "cui_prop_vec4",
                     "cui_accordion_begin", "cui_tree_begin")})
    check("layout containers still have no component page",
          all(api["calls"].get(n, {}).get("page") is None for n in ("cui_box", "cui_row", "cui_column", "cui_scroll", "cui_split")),
          {n: api["calls"].get(n, {}).get("page") for n in ("cui_box", "cui_row", "cui_column", "cui_scroll", "cui_split")})
    check("cui_textf is variadic", api["calls"].get("cui_textf", {}).get("variadic") is True)
    check("cui_voice_orb is deprecated", api["calls"].get("cui_voice_orb", {}).get("deprecated") is True)
    check("cui_app_desc is a data struct", "title" in [f["name"] for f in api["data_structs"].get("cui_app_desc", {}).get("fields", [])])

    # enums, in declaration order with their values
    names = {}
    for h in headers:
        for m in re.finditer(r"typedef\s+enum\s+(cui_\w+)\s*\{([^}]*)\}", flat[h]):
            names[m.group(1)] = re.findall(r"\b(CUI_\w+)\b(?!\s*\()", re.sub(r"=[^,]*", "", m.group(2)))
    got = {n: [v["name"] for v in e["values"]] for n, e in api["enums"].items()}
    check("enums: every one, constants in header order", got == names,
          [n for n in set(got) | set(names) if got.get(n) != names.get(n)])
    keys_ = api["enums"]["cui_key"]["values"]
    check("cui_key starts CUI_KEY_NONE = 0, CUI_KEY_TAB = 1 and counts up",
          keys_[0] == {"name": "CUI_KEY_NONE", "value": 0, "doc": ""} and keys_[1]["name"] == "CUI_KEY_TAB"
          and [v["value"] for v in keys_] == list(range(len(keys_))), keys_[:3])
    check("cui_mod values are bit flags", [v["value"] for v in api["enums"]["cui_mod"]["values"]] == [1, 2, 4, 8])
    check("cui_cursor is there", "CUI_CURSOR_ARROW" in [v["name"] for v in api["enums"].get("cui_cursor", {"values": []})["values"]])
    flags = {v["name"]: v["value"] for e in api["unnamed_enums"] for v in e["values"]}
    check("unnamed enums: CUI_CHANGED = 1, CUI_SUBMITTED = 2", flags.get("CUI_CHANGED") == 1 and flags.get("CUI_SUBMITTED") == 2)

    # colors and icons
    colors = re.findall(r"^#define\s+(CUI_COLOR_\w+)", read("include/cui/cui.h"), re.M)
    check("colors: every CUI_COLOR_ macro in order", [c["name"] for c in api["colors"]] == colors)
    check("CUI_COLOR_ACCENT is the accent token", next(c for c in api["colors"] if c["name"] == "CUI_COLOR_ACCENT")["token"] == "CUI_TOKEN_ACCENT")
    icons = re.findall(r"^#define\s+(CUI_ICON_\w+)", read("include/cui/cui_icons.h"), re.M)
    check("icons: every CUI_ICON_ macro in order (%d)" % len(icons), [i["name"] for i in api["icons"]] == icons and len(icons) > 100)
    check("CUI_ICON_TRASH_2 is Lucide's trash-2", any(i["name"] == "CUI_ICON_TRASH_2" and i["lucide"] == "trash-2"
                                                         and 0xE000 <= i["codepoint"] <= 0xF8FF for i in api["icons"]))

    print("%d failed" % failures if failures else "all passed")
    return 1 if failures else 0


if __name__ == "__main__":
    sys.exit(main())
