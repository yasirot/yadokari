#!/usr/bin/env python3
"""Docker Hub からイメージの層 (tar.gz) を取る (docker は使わない。レジストリの HTTP API だけ)。

使い方: dockerhub-pull.py イメージ[:タグ] 出力ディレクトリ
  例: dockerhub-pull.py busybox:musl ~/lkl/cache/busybox
linux/amd64 の層を 出力ディレクトリ/<ダイジェスト>.tar.gz に置き、層のパスを下から順に1行ずつ表示する。
層はダイジェスト (sha256) で確かめる。同じダイジェストのファイルがあれば取り直さない。
"""
import hashlib
import json
import os
import sys
import urllib.request

REGISTRY = "https://registry-1.docker.io"
INDEX_TYPES = ",".join([
    "application/vnd.oci.image.index.v1+json",
    "application/vnd.docker.distribution.manifest.list.v2+json",
    "application/vnd.oci.image.manifest.v1+json",
    "application/vnd.docker.distribution.manifest.v2+json",
])


def get(url, token, accept=None):
    req = urllib.request.Request(url, headers={"Authorization": f"Bearer {token}"})
    if accept:
        req.add_header("Accept", accept)
    return urllib.request.urlopen(req, timeout=60)


def main():
    ref, outdir = sys.argv[1], sys.argv[2]
    name, _, tag = ref.partition(":")
    tag = tag or "latest"
    if "/" not in name:
        name = "library/" + name
    with urllib.request.urlopen("https://auth.docker.io/token?service=registry.docker.io"
                                f"&scope=repository:{name}:pull", timeout=60) as r:
        token = json.load(r)["token"]

    with get(f"{REGISTRY}/v2/{name}/manifests/{tag}", token, INDEX_TYPES) as r:
        man = json.load(r)
    if "manifests" in man:  # マルチアーキテクチャの一覧から linux/amd64 を選ぶ
        dig = next(m["digest"] for m in man["manifests"]
                   if m.get("platform", {}).get("os") == "linux"
                   and m.get("platform", {}).get("architecture") == "amd64")
        with get(f"{REGISTRY}/v2/{name}/manifests/{dig}", token, INDEX_TYPES) as r:
            man = json.load(r)

    os.makedirs(outdir, exist_ok=True)
    for layer in man["layers"]:
        dig = layer["digest"]
        algo, _, hexd = dig.partition(":")
        if algo != "sha256":
            sys.exit(f"知らないダイジェスト: {dig}")
        path = os.path.join(outdir, hexd + ".tar.gz")
        if not os.path.exists(path):
            h = hashlib.sha256()
            with get(f"{REGISTRY}/v2/{name}/blobs/{dig}", token) as r, open(path + ".part", "wb") as f:
                while chunk := r.read(1 << 20):
                    h.update(chunk)
                    f.write(chunk)
            if h.hexdigest() != hexd:
                os.remove(path + ".part")
                sys.exit(f"ダイジェストが合いません: {dig}")
            os.replace(path + ".part", path)
        print(path)


main()
