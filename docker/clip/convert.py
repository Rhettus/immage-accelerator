# SPDX-License-Identifier: GPL-3.0-only
"""Prepare memory-mapped CLIP models. Run once, on a computer with 3 GB of free RAM.

Usage: python convert.py MODEL_DIR

MODEL_DIR holds onnx/text_model.onnx and onnx/vision_model.onnx. The result goes
to MODEL_DIR/onnx_mapped; copy that directory next to `onnx` on the NAS. The
weights are unchanged, so existing embeddings stay valid.
"""

import json
import os
import shutil
import sys
import tempfile
from pathlib import Path

import numpy as np
import onnxruntime as ort

import mapped
from model import ASSETS, mapped_session, plain_session, verify_assets

MAX_DIFFERENCE = 1e-4


def _sample(session):
    generator = np.random.default_rng(0)
    feed = {}
    for item in session.get_inputs():
        if item.name == "pixel_values":
            feed[item.name] = generator.standard_normal((1, 3, 224, 224), dtype=np.float32)
        elif item.name == "input_ids":
            feed[item.name] = np.asarray([[49406, 320, 1125, 539, 320, 2368] + [49407] * 71], dtype=np.int64)
        else:
            feed[item.name] = np.asarray([[1] * 7 + [0] * 70], dtype=np.int64)
    return feed


def _embed(session, feed):
    vector = session.run([f"{'image' if 'pixel_values' in feed else 'text'}_embeds"], feed)[0][0]
    return vector / np.linalg.norm(vector)


def convert(root, tower):
    source_name = f"onnx/{tower}_model.onnx"
    source = root / source_name
    verify_assets(root, (source_name,))
    target = root / mapped.DIRECTORY
    target.mkdir(exist_ok=True)
    work = Path(tempfile.mkdtemp(prefix=f".{tower}-", dir=target))
    try:
        options = ort.SessionOptions()
        # The highest level adds optimizations for this CPU only; the NAS may differ.
        options.graph_optimization_level = ort.GraphOptimizationLevel.ORT_ENABLE_EXTENDED
        options.optimized_model_filepath = str(work / mapped.model_name(tower))
        options.add_session_config_entry(
            "session.optimized_model_external_initializers_file_name", mapped.data_name(tower))
        options.add_session_config_entry(
            "session.optimized_model_external_initializers_min_size_in_bytes", "1024")
        ort.InferenceSession(str(source), sess_options=options, providers=["CPUExecutionProvider"])

        original = plain_session(source, 1)
        feed = _sample(original)
        expected = _embed(original, feed)
        del original
        actual = _embed(mapped_session(work / mapped.model_name(tower), 1), feed)
        difference = float(np.max(np.abs(expected - actual)))
        if not difference <= MAX_DIFFERENCE:
            raise RuntimeError(f"{tower}: converted model differs from the original ({difference:g})")

        names = (mapped.model_name(tower), mapped.data_name(tower))
        manifest = {
            "format": mapped.FORMAT,
            "source_sha256": ASSETS[source_name],
            "onnxruntime": ort.__version__,
            "files": {name: mapped.sha256(work / name) for name in names},
        }
        # The manifest goes last: without it the worker ignores the other files.
        manifest_file = mapped.manifest_path(root, tower)
        manifest_file.unlink(missing_ok=True)
        for name in names:
            (work / name).chmod(0o644)
            os.replace(work / name, target / name)
        pending = work / manifest_file.name
        pending.write_text(json.dumps(manifest, indent=2) + "\n")
        pending.chmod(0o644)
        os.replace(pending, manifest_file)
        print(f"{tower}: ready (largest difference {difference:.1e})", flush=True)
    finally:
        shutil.rmtree(work, ignore_errors=True)


def main():
    if len(sys.argv) != 2:
        sys.exit("Usage: convert.py MODEL_DIR")
    root = Path(sys.argv[1]).resolve()
    for tower in ("text", "vision"):
        convert(root, tower)


if __name__ == "__main__":
    main()
