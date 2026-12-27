#!/usr/bin/env python3
"""Derive the ten-second Firefox encoder from the pinned Whisper Large v3 IR."""

import argparse
import json
from pathlib import Path
import shutil
import struct
import tempfile
import xml.etree.ElementTree as ET


def shorten_encoder(source, destination):
    graph_name = "openvino_encoder_model.xml"
    weights_name = "openvino_encoder_model.bin"
    graph = ET.parse(source / graph_name)
    shutil.copyfile(source / weights_name, destination / weights_name)
    position_tables = 0
    reshapes = 0
    with (destination / weights_name).open("r+b") as output, (source / weights_name).open("rb") as original:
        for layer in graph.findall(".//layer"):
            data = layer.find("data")
            if data is None:
                continue
            if layer.get("type") == "Parameter":
                if data.get("shape") != "?,?,3000":
                    raise ValueError("Unexpected Whisper encoder input shape")
                data.set("shape", "?,?,1000")
            if layer.get("type") != "Const":
                continue
            if data.get("shape") == "1, 1500, 1280":
                size = int(data.get("size"))
                if size != 1500 * 1280 * 4:
                    raise ValueError("Unexpected position table size")
                data.set("size", str(size // 3))
                data.set("shape", "1, 500, 1280")
                position_tables += 1
            size = int(data.get("size"))
            if data.get("element_type") in ("i32", "i64") and 0 < size <= 1024:
                offset = int(data.get("offset"))
                dtype = "<i" if data.get("element_type") == "i32" else "<q"
                original.seek(offset)
                values = [value for (value,) in struct.iter_unpack(dtype, original.read(size))]
                if 1500 in values:
                    output.seek(offset)
                    output.write(b"".join(struct.pack(dtype, 500 if value == 1500 else value) for value in values))
                    reshapes += 1

    if (position_tables, reshapes) != (1, 128):
        raise ValueError("Expected the pinned Whisper Large v3 INT4 encoder graph")
    for dimension in graph.findall(".//port/dim"):
        dimension.text = {"1500": "500", "3000": "1000"}.get(dimension.text, dimension.text)
    graph.write(destination / graph_name, encoding="utf-8", xml_declaration=True)


def derive(source, destination):
    if destination.exists():
        raise FileExistsError(destination)
    destination.parent.mkdir(parents=True, exist_ok=True)
    with tempfile.TemporaryDirectory(dir=destination.parent) as directory:
        staging = Path(directory) / destination.name
        staging.mkdir()
        for path in source.iterdir():
            if path.name.startswith("openvino_encoder_model."):
                continue
            target = staging / path.name
            if path.name == "config.json":
                config = json.loads(path.read_text())
                if config.get("max_source_positions") != 1500:
                    raise ValueError("Expected a 30-second source model")
                config["max_source_positions"] = 500
                target.write_text(json.dumps(config))
            elif path.name == "preprocessor_config.json":
                config = json.loads(path.read_text())
                if config.get("nb_max_frames") != 3000:
                    raise ValueError("Expected a 30-second source preprocessor")
                config.update(chunk_length=10, n_samples=160000, nb_max_frames=1000)
                target.write_text(json.dumps(config))
            else:
                shutil.copyfile(path, target)
        shorten_encoder(source, staging)
        staging.rename(destination)


if __name__ == "__main__":
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("source", type=Path)
    parser.add_argument("destination", type=Path)
    args = parser.parse_args()
    derive(args.source, args.destination)
