#!/usr/bin/env python3
# -*- coding: utf-8 -*-
"""Repack ECLISE/ROW framework APKs (v7a-only), zipalign, sign, verify, print hashes."""
import hashlib, os, subprocess, sys, zipfile
from pathlib import Path

ROOT = Path(__file__).resolve().parent.parent
WORK = ROOT / "work"
TMP = WORK / "newfeat" / "pkg"
TMP.mkdir(parents=True, exist_ok=True)
BT = ROOT / "elm-studio/.toolchain/android-sdk/build-tools/34.0.0"
ZALIGN = str(BT / "zipalign.exe")
SIGNER = str(BT / ("apksigner.bat" if os.name == "nt" else "apksigner"))
KS = str(WORK / "eclise.keystore")
ROW_SRC = str(Path(r"C:\Users\apples1949\Downloads\com.ea.game.pvz2_row_9.8.1-702_minAPI19(arm64-v8a,armeabi-v7a)(nodpi)_apkmirror.com.apk.1"))

def run(cmd, **kw):
    r = subprocess.run(cmd, capture_output=True, text=True, **kw)
    if r.returncode != 0:
        print("FAILED:", cmd, "\n", r.stdout[-2000:], r.stderr[-2000:]); sys.exit(1)
    return r.stdout

def md5(p):
    h = hashlib.md5()
    with open(p, "rb") as f:
        for b in iter(lambda: f.read(1 << 20), b""): h.update(b)
    return h.hexdigest()

def strip_sign(src, dst):
    zin = zipfile.ZipFile(src); zout = zipfile.ZipFile(dst, "w", zipfile.ZIP_DEFLATED)
    for it in zin.infolist():
        if it.filename.startswith("lib/arm64-v8a/"): continue
        if it.filename.startswith("META-INF/") and it.filename.rsplit(".", 1)[-1].upper() in ("MF", "SF", "RSA", "DSA", "EC"): continue
        # Preserve original compression type/alignment metadata: Android R+ requires
        # resources.arsc to stay STORED (uncompressed) or PackageManager rejects -124.
        zout.writestr(it, zin.read(it.filename))
    zout.close(); zin.close()

def package(src, out_path):
    tag = Path(out_path).stem
    unsigned = TMP / (tag + "_unsigned.apk")
    aligned = TMP / (tag + "_aligned.apk")
    strip_sign(src, unsigned)
    run([ZALIGN, "-f", "-p", "4", str(unsigned), str(aligned)])
    r = run([SIGNER, "sign", "--ks", KS, "--ks-pass", "pass:123456", "--key-pass", "pass:123456", "--ks-key-alias", "eclise", "--out", str(out_path), str(aligned)])
    v = run([SIGNER, "verify", "--verbose", str(out_path)])
    print("PACKAGED", out_path.name, os.path.getsize(out_path), md5(out_path))
    print(" verify:", [l for l in v.splitlines() if "Verifies" in l or "Verified" in l][:2])

def main():
    print("=== ECLISE ===")
    run([sys.executable, str(ROOT / "tools/build_fw_apk.py")])
    package(WORK / "eclise_fw.apk", WORK / "ECLISE_framework_signed.apk")
    print("=== ROW ===")
    run([sys.executable, str(ROOT / "tools/build_fw_apk.py"),
         "--src", ROW_SRC, "--dst", str(WORK / "row981/row_fw.apk"),
         "--v7a", str(WORK / "row981/patched/libPVZ2.so"),
         "--a64", str(WORK / "row981/patched/libPVZ2_arm64_patched.so")])
    package(WORK / "row981/row_fw.apk", WORK / "ROW_981_framework_signed.apk")

if __name__ == "__main__":
    main()
