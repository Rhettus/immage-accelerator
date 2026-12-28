# SPDX-License-Identifier: GPL-3.0-only
"""Memory-mapped CLIP models prepared by convert.py.

The weights sit in a separate file that ONNX Runtime maps instead of copying, so
the system can reclaim them under memory pressure and read them back later.
"""

import hashlib
import json
from pathlib import Path

DIRECTORY = "onnx_mapped"
FORMAT = 1


def model_name(tower):
    return f"{tower}_model.onnx"


def data_name(tower):
    return f"{tower}_model.onnx.data"


def manifest_path(root, tower):
    return Path(root) / DIRECTORY / f"{tower}_model.json"


def sha256(path):
    with Path(path).open("rb") as source:
        return hashlib.file_digest(source, "sha256").hexdigest()


def find(root, tower, source_sha256):
    """Return the verified mapped model, or None when it was never prepared.

    Raises ValueError when the files are incomplete, damaged, or were made from
    another source model.
    """
    manifest_file = manifest_path(root, tower)
    try:
        manifest = json.loads(manifest_file.read_text())
    except FileNotFoundError:
        return None
    except (OSError, ValueError) as error:
        raise ValueError(f"unreadable manifest {manifest_file.name}") from error
    if not isinstance(manifest, dict) or manifest.get("format") != FORMAT:
        raise ValueError(f"unsupported manifest {manifest_file.name}")
    if manifest.get("source_sha256") != source_sha256:
        raise ValueError(f"{manifest_file.name} was made from another model")
    files = manifest.get("files")
    for name in (model_name(tower), data_name(tower)):
        try:
            valid = isinstance(files, dict) and sha256(manifest_file.parent / name) == files.get(name)
        except OSError as error:
            raise ValueError(f"cannot read {name}") from error
        if not valid:
            raise ValueError(f"{name} is damaged or incomplete")
    return manifest_file.parent / model_name(tower)
