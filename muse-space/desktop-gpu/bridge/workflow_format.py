#!/usr/bin/env python3
"""Single-file ComfyUI workflow format: canvas UI + embedded API template.

Each workflow .json is a normal ComfyUI *UI* workflow (nodes/links), so it
opens directly on the canvas by drag-and-drop / Open. The exact API-format
template the watcher submits is embedded at extra.muse_api, so there is no
separate -ui.json pair to keep in sync.

Source of truth is extra.muse_api. After editing it (or a pure API file),
regenerate the canvas view in the same file:

    python bridge/workflow_format.py --comfy http://127.0.0.1:8188 workflows/*.json

Watcher loading (load_template):
  1. UI file with extra.muse_api  -> embedded API template (exact ids)
  2. UI file without it (saved from canvas) -> convert UI->API using the
     running ComfyUI /object_info widget definitions
  3. Pure API file -> used as-is (legacy)
"""
import argparse, copy, json, sys, urllib.request
from pathlib import Path

WIDGET_TYPES = {"INT", "FLOAT", "STRING", "BOOLEAN", "COMBO"}

# Nodes not present in every ComfyUI install: input order / outputs needed to
# build the canvas view and to convert back. Widget inputs are listed in
# canvas order; link inputs are (name, type).
MANUAL_SPECS = {
    "UnetLoaderGGUF": {"widgets": ["unet_name"], "links": [],
                       "outputs": [("MODEL", "MODEL")]},
    "DualCLIPLoaderGGUF": {"widgets": ["clip_name1", "clip_name2", "type"],
                           "links": [], "outputs": [("CLIP", "CLIP")]},
    "INPAINT_LoadFooocusInpaint": {"widgets": ["head", "patch"], "links": [],
                                   "outputs": [("INPAINT_PATCH", "INPAINT_PATCH")]},
    "INPAINT_ApplyFooocusInpaint": {
        "widgets": [],
        "links": [("model", "MODEL"), ("patch", "INPAINT_PATCH"), ("latent", "LATENT")],
        "outputs": [("MODEL", "MODEL")]},
    "INPAINT_VAEEncodeInpaintConditioning": {
        "widgets": [],
        "links": [("positive", "CONDITIONING"), ("negative", "CONDITIONING"),
                  ("vae", "VAE"), ("pixels", "IMAGE"), ("mask", "MASK")],
        "outputs": [("positive", "CONDITIONING"), ("negative", "CONDITIONING"),
                    ("latent", "LATENT")]},
}

# Canvas-friendly stand-ins for watcher placeholders (embedded API keeps them).
PLACEHOLDER_UI = {
    "{{PROMPT}}": "describe the edit",
    "{{NEGATIVE_PROMPT}}": "blurry, distorted, watermark",
    "{{MASK_PROMPT}}": "the main subject",
    "{{INPUT_IMAGE}}": "example.png",
    "{{INPUT_IMAGE_2}}": "example.png",
    "{{MASK_IMAGE}}": "example.png",
    "{{SEED}}": 43, "{{STEPS}}": 20, "{{STRENGTH}}": 0.85,
    "{{OUTPUT_PREFIX}}": "muse_result",
}


def _is_ref(v):
    return (isinstance(v, list) and len(v) == 2
            and isinstance(v[0], (str, int)) and isinstance(v[1], int))


def _spec(class_type, object_info):
    """Return (widget_names, link_inputs, outputs, widget_meta)."""
    if class_type in MANUAL_SPECS:
        m = MANUAL_SPECS[class_type]
        return list(m["widgets"]), list(m["links"]), list(m["outputs"]), {}
    info = (object_info or {}).get(class_type)
    if not info:
        return None
    widgets, links, meta = [], [], {}
    for group in ("required", "optional"):
        for name, spec in (info.get("input", {}).get(group) or {}).items():
            typ = spec[0] if isinstance(spec, list) and spec else None
            opts = spec[1] if isinstance(spec, list) and len(spec) > 1 and isinstance(spec[1], dict) else {}
            meta[name] = (typ, opts)
            if (isinstance(typ, list) or typ in WIDGET_TYPES) and not opts.get("forceInput"):
                widgets.append(name)
            else:
                links.append((name, typ if isinstance(typ, str) else "*"))
    outputs = list(zip(info.get("output_name") or info.get("output") or [],
                       info.get("output") or []))
    return widgets, links, outputs, meta


def _default(typ, opts):
    if "default" in opts:
        return opts["default"]
    if isinstance(typ, list):
        return typ[0] if typ else ""
    if typ == "COMBO":
        return (opts.get("options") or [""])[0]
    return {"INT": 0, "FLOAT": 0.0, "STRING": "", "BOOLEAN": False}.get(typ, "")


def _ui_value(v):
    return PLACEHOLDER_UI.get(v, v) if isinstance(v, str) else v


def api_to_ui(api, object_info=None):
    """Build a canvas UI workflow from an API template, embedding the API."""
    api = {k: v for k, v in api.items() if isinstance(v, dict) and "class_type" in v}
    # depth for layout columns
    depth = {}

    def dep(nid, seen=()):
        if nid in depth:
            return depth[nid]
        if nid in seen or nid not in api:
            return 0
        refs = [str(v[0]) for v in api[nid].get("inputs", {}).values() if _is_ref(v)]
        depth[nid] = 0 if not refs else 1 + max(dep(r, seen + (nid,)) for r in refs)
        return depth[nid]

    for nid in api:
        dep(nid)
    ui_id = {nid: i + 1 for i, nid in enumerate(api)}
    links, nodes, link_id = [], [], 0
    rows = {}
    for order, (nid, node) in enumerate(api.items()):
        ct, inputs = node["class_type"], node.get("inputs", {})
        spec = _spec(ct, object_info)
        if spec is None:  # unknown node: infer from API values
            widgets = [k for k, v in inputs.items() if not _is_ref(v)]
            link_ins = [(k, "*") for k, v in inputs.items() if _is_ref(v)]
            max_slot = max([v[1] for n in api.values() for v in n.get("inputs", {}).values()
                            if _is_ref(v) and str(v[0]) == nid], default=-1)
            outputs = [(f"out{i}", "*") for i in range(max_slot + 1)]
            meta = {}
        else:
            widgets, link_ins, outputs, meta = spec
        # link inputs present in API but not in spec (version drift) still show
        for k, v in inputs.items():
            if _is_ref(v) and k not in [n for n, _ in link_ins]:
                link_ins.append((k, "*"))
        ui_inputs = []
        for name, typ in link_ins:
            v = inputs.get(name)
            if _is_ref(v) and str(v[0]) in ui_id:
                link_id += 1
                links.append([link_id, ui_id[str(v[0])], v[1], ui_id[nid],
                              len(ui_inputs), typ])
                ui_inputs.append({"name": name, "type": typ, "link": link_id})
            else:
                ui_inputs.append({"name": name, "type": typ, "link": None})
        widgets_values = []
        for name in widgets:
            if name in inputs and not _is_ref(inputs[name]):
                widgets_values.append(_ui_value(inputs[name]))
            else:
                typ, opts = meta.get(name, (None, {}))
                widgets_values.append(_default(typ, opts))
            typ, opts = meta.get(name, (None, {}))
            if opts.get("control_after_generate"):
                widgets_values.append("fixed")
            if opts.get("image_upload"):
                widgets_values.append("image")
        col = depth.get(nid, 0)
        row = rows.get(col, 0); rows[col] = row + 1
        title = (node.get("_meta") or {}).get("title")
        ui_node = {
            "id": ui_id[nid], "type": ct,
            "pos": [40 + col * 360, 40 + row * 240],
            "size": [320, 200], "flags": {}, "order": order, "mode": 0,
            "inputs": ui_inputs,
            "outputs": [{"name": n, "type": t, "links": None, "slot_index": i}
                        for i, (n, t) in enumerate(outputs)],
            "properties": {"Node name for S&R": ct, "muse_api_id": nid},
            "widgets_values": widgets_values,
        }
        if title:
            ui_node["title"] = title
        nodes.append(ui_node)
    for link in links:  # back-fill output link lists
        src = nodes[link[1] - 1]
        while len(src["outputs"]) <= link[2]:
            src["outputs"].append({"name": f"out{len(src['outputs'])}", "type": link[5],
                                   "links": None, "slot_index": len(src["outputs"])})
        out = src["outputs"][link[2]]
        out["links"] = (out["links"] or []) + [link[0]]
    return {
        "last_node_id": len(nodes), "last_link_id": link_id,
        "nodes": nodes, "links": links, "groups": [], "config": {},
        "extra": {"ds": {"scale": 0.7, "offset": [0, 0]},
                  "muse_format": 1, "muse_api": copy.deepcopy(api)},
        "version": 0.4,
    }


def ui_to_api(ui, object_info):
    """Convert a canvas-saved UI workflow to API format via /object_info."""
    if not object_info:
        raise ValueError("UI workflow without embedded muse_api needs a running "
                         "ComfyUI /object_info to convert; start ComfyUI or "
                         "regenerate with workflow_format.py")
    link_src = {l[0]: (str(l[1]), l[2]) for l in ui.get("links", [])}
    api = {}
    for node in ui.get("nodes", []):
        if node.get("mode", 0) != 0:
            continue
        ct = node["type"]
        spec = _spec(ct, object_info)
        if spec is None:
            raise ValueError(f"unknown node type {ct!r} (not in ComfyUI /object_info)")
        widgets, _links, _outs, meta = spec
        inputs, values = {}, list(node.get("widgets_values") or [])
        for name in widgets:
            if not values:
                break
            inputs[name] = values.pop(0)
            _typ, opts = meta.get(name, (None, {}))
            if opts.get("control_after_generate") and values:
                values.pop(0)
            if opts.get("image_upload") and values:
                values.pop(0)
        for inp in node.get("inputs", []):
            if inp.get("link") is not None and inp["link"] in link_src:
                src, slot = link_src[inp["link"]]
                inputs[inp["name"]] = [src, slot]
        api[str(node["id"])] = {"class_type": ct, "inputs": inputs}
    return api


def extract_api(data):
    """API template from a loaded workflow file dict, or None if pure UI."""
    if isinstance(data.get("nodes"), list):
        embedded = (data.get("extra") or {}).get("muse_api")
        return copy.deepcopy(embedded) if isinstance(embedded, dict) else None
    return copy.deepcopy(data)


def load_template(path, base=None):
    """Load a workflow file as an API template for the watcher."""
    data = json.loads(Path(path).read_text())
    api = extract_api(data)
    if api is not None:
        return api
    object_info = None
    if base:
        with urllib.request.urlopen(base.rstrip("/") + "/object_info", timeout=30) as r:
            object_info = json.loads(r.read())
    return ui_to_api(data, object_info)


def sync_file(path, object_info=None):
    data = json.loads(Path(path).read_text())
    api = extract_api(data)
    if api is None:
        raise ValueError(f"{path}: pure UI workflow, no embedded muse_api to sync from")
    ui = api_to_ui(api, object_info)
    Path(path).write_text(json.dumps(ui, indent=2) + "\n")
    return len(ui["nodes"]), len(ui["links"])


def main(argv=None):
    p = argparse.ArgumentParser(description=__doc__)
    p.add_argument("files", nargs="+")
    p.add_argument("--comfy", default="http://127.0.0.1:8188",
                   help="ComfyUI base URL for /object_info (widget order/defaults)")
    p.add_argument("--object-info", help="saved /object_info JSON instead of --comfy")
    a = p.parse_args(argv)
    object_info = None
    if a.object_info:
        object_info = json.loads(Path(a.object_info).read_text())
    elif a.comfy:
        try:
            with urllib.request.urlopen(a.comfy.rstrip("/") + "/object_info", timeout=15) as r:
                object_info = json.loads(r.read())
        except Exception as e:
            print(f"warning: no /object_info from {a.comfy} ({e}); "
                  "unknown nodes inferred from API values", file=sys.stderr)
    for f in a.files:
        n, l = sync_file(f, object_info)
        print(f"{f}: canvas UI {n} nodes / {l} links + embedded muse_api")
    return 0


if __name__ == "__main__":
    raise SystemExit(main())
