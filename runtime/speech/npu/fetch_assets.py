#!/usr/bin/env python3
"""Download the pinned Linux x86_64 speech runtime additions and official Whisper IR."""

import argparse
import concurrent.futures
import hashlib
import json
from pathlib import Path
import tempfile
from urllib.request import urlopen


WHEELS = {
    "openvino_genai.whl": (
        "https://files.pythonhosted.org/packages/dd/08/255d28531ea576648380fefbf7329e6b82d806a71013738e672136609260/openvino_genai-2026.4.1.0-2636-cp314-cp314-manylinux_2_28_x86_64.whl",
        "1d05fd35ede9a84bb61bdaec513093e7a8f11cc5f5b4819845f83970dc3c027f",
    ),
    "openvino_tokenizers.whl": (
        "https://files.pythonhosted.org/packages/8d/63/03b056370f6fa951256a1190b56e582b9315cab559e5338b3133b6eb87b1/openvino_tokenizers-2026.4.1.0-py3-none-manylinux_2_28_x86_64.whl",
        "f30dc9d6dd9e485b10495bcf72fc257f33bf35938da783fbb8f17c98c5ab517f",
    ),
    "onnxruntime.whl": (
        "https://files.pythonhosted.org/packages/94/b5/cd55e7f1dfcf2e5fbf3a6915a8c6b4cf81df091e81de2db40e58357ffba4/onnxruntime-1.32.0-cp314-cp314-manylinux_2_28_x86_64.whl",
        "48b878f9551d465aa79ee94ecaf49a1f6b5d27f2975efa775ded374db14d0af1",
    ),
}
MODELS = {
    "turbo": ("OpenVINO/whisper-large-v3-turbo-int8-ov", "b568445dd5dc8c695bde596f8acbb4694fd6ba64"),
    "tiny": ("OpenVINO/whisper-tiny-int8-ov", "a850762d97243dee30f46ca309720541af619ab0"),
    "base": ("OpenVINO/whisper-base-int8-ov", "0606293f0511136ada21755a265492f623a934b8"),
    "small": ("OpenVINO/whisper-small-int8-ov", "5b831719e093f86e1970be663e524fe001489f9b"),
    "medium-int4": ("OpenVINO/whisper-medium-int4-ov", "14bba652dc6604717bf1cbdf358645d414548522"),
    "large-v3-int4": ("OpenVINO/whisper-large-v3-int4-ov", "95f08bc1b2b53dafaecae3d806b056adecc0be33"),
}


def checksum(path, size, mode):
    if path.stat().st_size != size:
        return None
    h = hashlib.sha256() if mode == "sha256" else hashlib.sha1(f"blob {size}\0".encode())
    with path.open("rb") as file:
        for chunk in iter(lambda: file.read(1024 * 1024), b""):
            h.update(chunk)
    return h.hexdigest()


def fetch(path, url, expected, size, mode):
    if path.exists() and checksum(path, size, mode) == expected:
        return
    with tempfile.NamedTemporaryFile(dir=path.parent, delete=False) as file:
        tmp = Path(file.name)
        try:
            with urlopen(url, timeout=60) as response:
                for chunk in iter(lambda: response.read(1024 * 1024), b""):
                    file.write(chunk)
            file.flush()
            if checksum(tmp, size, mode) != expected:
                raise ValueError(f"Checksum mismatch: {path.name}")
            tmp.chmod(0o644)
            tmp.replace(path)
        finally:
            tmp.unlink(missing_ok=True)
    print(f"Verified {path.name}", flush=True)


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("output", type=Path)
    parser.add_argument("--model", default="base", choices=MODELS)
    args = parser.parse_args()
    args.output.mkdir(parents=True, exist_ok=True)
    model = args.output / f"whisper-{args.model}"
    model.mkdir(exist_ok=True)
    jobs = []
    jobs.append((
        args.output / "silero-vad.onnx",
        "https://raw.githubusercontent.com/snakers4/silero-vad/v6.2.1/src/silero_vad/data/silero_vad.onnx",
        "1a153a22f4509e292a94e67d6f9b85e8deb25b4988682b7e174c65279d8788e3",
        2327524,
        "sha256",
    ))
    sizes = {"openvino_genai.whl": 6660381, "openvino_tokenizers.whl": 1857119, "onnxruntime.whl": 27780528}
    for name, (url, sha) in WHEELS.items():
        jobs.append((args.output / name, url, sha, sizes[name], "sha256"))
    repo, rev = MODELS[args.model]
    with urlopen(f"https://huggingface.co/api/models/{repo}/tree/{rev}", timeout=15) as result:
        for file in json.load(result):
            name = file["path"]
            if file["type"] != "file" or "/" in name or name.startswith("."):
                continue
            lfs = file.get("lfs")
            expected = lfs["oid"] if lfs else file["oid"]
            url = f"https://huggingface.co/{repo}/resolve/{rev}/{name}"
            jobs.append((model / name, url, expected, file["size"], "sha256" if lfs else "git"))
    with concurrent.futures.ThreadPoolExecutor(max_workers=6) as pool:
        for future in [pool.submit(fetch, *job) for job in jobs]:
            future.result()


if __name__ == "__main__":
    main()
