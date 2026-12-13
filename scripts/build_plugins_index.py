#!/usr/bin/env python3
"""Validates every plugin under plugins/<id>/plugin.json and builds plugins/index.json."""

import hashlib
import json
import os
import re
import sys

ROOT = os.path.dirname(os.path.dirname(os.path.abspath(__file__)))
PLUGINS_DIR = os.path.join(ROOT, "plugins")
INDEX_PATH = os.path.join(PLUGINS_DIR, "index.json")
ID_RE = re.compile(r"^[a-z0-9][a-z0-9_-]{1,47}$")
TOOL_RE = re.compile(r"^[a-z][a-z0-9_]{2,47}$")
ALLOWED_RUNNERS = {"native", "station", "http", "wol", "mqtt", "shell"}
KNOWN_PERMISSIONS = {
    "assistant.announce",
    "assistant.profile",
    "assistant.preview",
    "led.animation",
    "led.indicator",
    "storage.kv",
    "net.outbound",
    "net.local",
    "http.route",
    "system.shell",
}
JSON_PLUGIN_PERMISSIONS = {"storage.kv", "net.outbound"}
ALLOWED_UI_MODES = {"generic", "dsp", "personas", "alerts", "schema"}


def sha256_bytes(data: bytes) -> str:
    return hashlib.sha256(data).hexdigest()


def is_safe_rel_path(rel: str) -> bool:
    if not rel or len(rel) > 160 or rel.startswith("/") or "\\" in rel or ".." in rel:
        return False
    return bool(re.match(r"^[A-Za-z0-9._/-]+$", rel))


def validate_plugin(folder_name: str, mf_path: str) -> dict:
    with open(mf_path, "rb") as f:
        raw = f.read()
    mf = json.loads(raw.decode("utf-8"))
    if not isinstance(mf, dict):
        raise ValueError(f"{mf_path}: manifest must be JSON object")
    pid = mf.get("id", "")
    if pid != folder_name:
        raise ValueError(f"{mf_path}: id '{pid}' must match folder name '{folder_name}'")
    if not ID_RE.match(pid):
        raise ValueError(f"{mf_path}: invalid id '{pid}'")
    for req in ("name", "version", "description"):
        if not isinstance(mf.get(req), str) or not mf[req].strip():
            raise ValueError(f"{mf_path}: missing non-empty '{req}'")

    tools = mf.get("tools", [])
    if not isinstance(tools, list):
        raise ValueError(f"{mf_path}: tools must be a list")
    tool_names = []
    for t in tools:
        tn = t.get("name", "")
        if not TOOL_RE.match(tn):
            raise ValueError(f"{mf_path}: invalid tool name '{tn}'")
        runner = t.get("runner")
        if not isinstance(runner, dict) or runner.get("type") not in ALLOWED_RUNNERS:
            raise ValueError(f"{mf_path}: tool '{tn}' has invalid runner")
        tool_names.append(tn)

    actions = mf.get("actions", [])
    if not isinstance(actions, list):
        raise ValueError(f"{mf_path}: actions must be a list")
    for a in actions:
        runner = a.get("runner")
        if not isinstance(runner, dict) or runner.get("type") not in ALLOWED_RUNNERS:
            raise ValueError(f"{mf_path}: action '{a.get('id')}' has invalid runner")

    api_version = mf.get("apiVersion")
    if api_version is not None and (not isinstance(api_version, int) or api_version < 2):
        raise ValueError(f"{mf_path}: apiVersion must be an integer >= 2")

    ui_mode = mf.get("uiMode", "generic")
    if not isinstance(ui_mode, str) or ui_mode not in ALLOWED_UI_MODES:
        raise ValueError(f"{mf_path}: unsupported uiMode '{ui_mode}'")

    permissions = mf.get("permissions", [])
    if not isinstance(permissions, list):
        raise ValueError(f"{mf_path}: permissions must be a list")
    for perm in permissions:
        if perm not in KNOWN_PERMISSIONS:
            raise ValueError(f"{mf_path}: unknown permission '{perm}'")
        if not mf.get("builtin", False) and perm not in JSON_PLUGIN_PERMISSIONS:
            raise ValueError(f"{mf_path}: permission '{perm}' requires a built-in plugin")

    files_meta = mf.get("files", [])
    if files_meta:
        plugin_dir = os.path.dirname(mf_path)
        for entry in files_meta:
            rel = entry.get("path", "")
            if not is_safe_rel_path(rel):
                raise ValueError(f"{mf_path}: unsafe file path '{rel}'")
            fpath = os.path.join(plugin_dir, rel)
            if not os.path.isfile(fpath):
                raise ValueError(f"{mf_path}: declared file missing: {rel}")
            with open(fpath, "rb") as bf:
                actual_sha = sha256_bytes(bf.read())
            if entry.get("sha256") and entry["sha256"].lower() != actual_sha:
                raise ValueError(f"{mf_path}: sha256 mismatch for {rel}")

    return {
        "id": pid,
        "name": mf["name"],
        "version": mf["version"],
        "author": mf.get("author", "OpenStation"),
        "category": mf.get("category", "Система"),
        "icon": mf.get("icon", "/sprites/plugin.svg"),
        "uiMode": mf.get("uiMode", "generic"),
        "builtin": bool(mf.get("builtin", False)),
        "apiVersion": api_version if api_version is not None else 2,
        "permissions": permissions,
        "description": mf["description"],
        "manifestSha256": sha256_bytes(raw),
        "tools": tool_names,
        "hasSettings": bool(mf.get("settingsSchema")),
        "actionsCount": len(actions),
    }


def local_unreleased() -> dict:
    """Read source-only exclusions; never silently turn them into release entries."""
    path = os.path.join(PLUGINS_DIR, "local-unreleased.json")
    if not os.path.isfile(path):
        return {}
    with open(path, "r", encoding="utf-8") as source:
        data = json.load(source)
    if not isinstance(data, dict) or set(data) - {"description", "plugins"}:
        raise ValueError(f"{path}: invalid local-unreleased document")
    rows = data.get("plugins")
    if not isinstance(rows, list):
        raise ValueError(f"{path}: plugins must be a list")
    excluded = {}
    allowed = {"id", "version", "status", "manifestPath", "reason"}
    for row in rows:
        if not isinstance(row, dict) or set(row) - allowed:
            raise ValueError(f"{path}: local entries cannot contain release URLs/hashes or unknown fields")
        pid = row.get("id")
        if not isinstance(pid, str) or not ID_RE.fullmatch(pid) or pid in excluded:
            raise ValueError(f"{path}: invalid or duplicate local plugin id")
        if row.get("status") != "unreleased" or row.get("manifestPath") != f"{pid}/plugin.json":
            raise ValueError(f"{path}: local plugin must reference its own unreleased manifest")
        if not isinstance(row.get("version"), str) or not row["version"].strip():
            raise ValueError(f"{path}: local plugin version is required")
        if "reason" in row and not isinstance(row["reason"], str):
            raise ValueError(f"{path}: local plugin reason must be text")
        excluded[pid] = row
    return excluded


def build_index() -> dict:
    entries = []
    excluded = local_unreleased()
    found = set()
    if os.path.isdir(PLUGINS_DIR):
        for name in sorted(os.listdir(PLUGINS_DIR)):
            pdir = os.path.join(PLUGINS_DIR, name)
            mf_path = os.path.join(pdir, "plugin.json")
            if os.path.isdir(pdir) and os.path.isfile(mf_path):
                # Local sources still get full manifest and payload-hash validation.
                entry = validate_plugin(name, mf_path)
                found.add(name)
                if name in excluded:
                    if entry["builtin"] or entry["version"] != excluded[name]["version"]:
                        raise ValueError(f"{mf_path}: local version mismatch or built-in release exclusion")
                    continue
                entries.append(entry)
    missing = set(excluded) - found
    if missing:
        raise ValueError("Local unreleased manifests not found: " + ", ".join(sorted(missing)))
    return {
        "schemaVersion": 2,
        "plugins": entries,
    }


def main() -> int:
    index = build_index()
    with open(INDEX_PATH, "w", encoding="utf-8", newline="\n") as out:
        json.dump(index, out, ensure_ascii=False, indent=2)
        out.write("\n")
    print(f"Generated plugins/index.json with {len(index['plugins'])} plugins.")
    return 0


if __name__ == "__main__":
    sys.exit(main())
