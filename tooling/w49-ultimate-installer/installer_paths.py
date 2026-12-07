"""Resolve maintainer-only installer paths without storing them in public history."""

import copy
import json
import os
from pathlib import Path


# Split so the source scanner can forbid the literal in executable tooling while
# still letting this loader diagnose scrubbed receipt values at runtime.
LOCAL_PATH_PLACEHOLDER = "<local" + " path>"
OVERLAY_ENV = "PIANO_USERLAND_RECORDS_LOCAL"
GPT_ENV = "PIANO_GPT_DIR"


def repo_root():
    configured = os.environ.get("PAD_INSTALL_REPO")
    if configured:
        return Path(configured).expanduser()
    return Path(__file__).resolve().parents[2]


def overlay_path(repo=None):
    configured = os.environ.get(OVERLAY_ENV)
    if configured is not None:
        if not configured.strip():
            raise ValueError(f"{OVERLAY_ENV} names an empty path")
        return Path(configured).expanduser()
    root = Path(repo) if repo is not None else repo_root()
    return root / "private/installer/userland-records.local.json"


def read_overlay(repo=None):
    path = overlay_path(repo)
    if not path.is_file():
        if os.environ.get(OVERLAY_ENV) is not None:
            raise ValueError(f"Local installer overlay is missing: {path} ({OVERLAY_ENV})")
        return {}
    try:
        value = json.loads(path.read_text())
    except (OSError, ValueError) as error:
        raise ValueError(f"Local installer overlay cannot be read: {path}: {error}") from None
    if not isinstance(value, dict):
        raise ValueError(f"Local installer overlay must be a JSON object: {path}")
    return value


def _fill_placeholders(public, local):
    """Fill only scrubbed values; public hashes and bindings always win."""
    if public == LOCAL_PATH_PLACEHOLDER:
        if isinstance(local, str) and local and local != LOCAL_PATH_PLACEHOLDER:
            return local
        return public
    if isinstance(public, dict):
        result = copy.deepcopy(public)
        if isinstance(local, dict):
            for key in result:
                if key in local:
                    result[key] = _fill_placeholders(result[key], local[key])
        return result
    if isinstance(public, list):
        result = copy.deepcopy(public)
        if isinstance(local, list):
            for index in range(min(len(result), len(local))):
                result[index] = _fill_placeholders(result[index], local[index])
        return result
    return copy.deepcopy(public)


def merge_records(public, overlay):
    """Merge release entries by their ESP SHA list, not by list position."""
    if not isinstance(public, dict) or not isinstance(public.get("releases"), list):
        raise ValueError("Userland records must be an object with a releases list")
    if not isinstance(overlay, dict):
        raise ValueError("Local userland overlay must be a JSON object")
    local_releases = overlay.get("releases", [])
    if not isinstance(local_releases, list):
        raise ValueError("Local userland overlay releases must be a list")
    by_esp = {}
    for record in local_releases:
        if not isinstance(record, dict) or not isinstance(record.get("esp_sha256"), list):
            raise ValueError("Each local overlay release must identify its esp_sha256 list")
        key = tuple(record["esp_sha256"])
        if not key or not all(isinstance(sha, str) for sha in key):
            raise ValueError("Local overlay release ESP SHA values must be strings")
        if key in by_esp:
            raise ValueError(f"Duplicate local overlay release for ESP {', '.join(key)}")
        by_esp[key] = record
    merged = copy.deepcopy(public)
    for index, record in enumerate(merged["releases"]):
        if not isinstance(record, dict) or not isinstance(record.get("esp_sha256"), list):
            raise ValueError(f"Invalid userland release at releases[{index}]")
        local = by_esp.get(tuple(record["esp_sha256"]))
        if local is not None:
            merged["releases"][index] = _fill_placeholders(record, local)
    return merged


def load_records(path, repo=None):
    source = Path(path)
    try:
        public = json.loads(source.read_text())
    except (OSError, ValueError) as error:
        raise ValueError(f"Userland records cannot be read: {source}: {error}") from None
    return merge_records(public, read_overlay(repo))


def configured_gpt_dir(repo=None):
    configured = os.environ.get(GPT_ENV)
    if configured is not None:
        if not configured.strip():
            raise ValueError(f"{GPT_ENV} names an empty path")
        return Path(configured).expanduser()
    overlay = read_overlay(repo)
    value = overlay.get("gpt_dir")
    if not isinstance(value, str) or not value.strip() or value == LOCAL_PATH_PLACEHOLDER:
        raise ValueError(
            f"GPT directory is not configured: set {GPT_ENV} or add gpt_dir to {overlay_path(repo)}"
        )
    return Path(value).expanduser()


def required_record_path(value, record_description):
    if value == LOCAL_PATH_PLACEHOLDER:
        raise ValueError(
            f"Unresolved {LOCAL_PATH_PLACEHOLDER} in {record_description}; "
            f"add its private value to {overlay_path()} or set {OVERLAY_ENV}"
        )
    if not isinstance(value, str) or not value:
        raise ValueError(f"Missing local path in {record_description}")
    return value


def release_description(release, field):
    shas = release.get("esp_sha256", []) if isinstance(release, dict) else []
    identity = ", ".join(shas) if shas else "unknown ESP"
    return f"userland release {identity}, field {field}"
