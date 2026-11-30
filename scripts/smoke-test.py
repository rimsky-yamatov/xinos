#!/usr/bin/env python3
"""起動確認: QEMU(UEFI)でイメージをヘッドレス起動し、画面をキャプチャして描画されているか調べる。

使い方: scripts/smoke-test.py iso <xinos.iso> | disk <xinos-install.img> [--wait 秒] [--keep PNG出力先ディレクトリ]
終了コード 0: デスクトップらしい画面が出た / 1: 出なかった
"""
import argparse, os, shutil, socket, subprocess, sys, tempfile, time, zlib, struct

OVMF_CODE = os.environ.get("OVMF_CODE", "/usr/share/OVMF/OVMF_CODE_4M.fd")
OVMF_VARS = os.environ.get("OVMF_VARS", "/usr/share/OVMF/OVMF_VARS_4M.fd")


def read_ppm(path):
    data = open(path, "rb").read()
    parts = data.split(b"\n", 3)          # P6 / W H / 255 / pixels
    w, h = map(int, parts[1].split())
    return w, h, parts[3]


def write_png(path, w, h, rgb):
    raw = b"".join(b"\x00" + rgb[y * w * 3:(y + 1) * w * 3] for y in range(h))
    def chunk(t, d):
        c = struct.pack(">I", len(d)) + t + d
        return c + struct.pack(">I", zlib.crc32(t + d) & 0xffffffff)
    png = b"\x89PNG\r\n\x1a\n" + chunk(b"IHDR", struct.pack(">IIBBBBB", w, h, 8, 2, 0, 0, 0))
    png += chunk(b"IDAT", zlib.compress(raw, 6)) + chunk(b"IEND", b"")
    open(path, "wb").write(png)


def stats(rgb):
    px = [rgb[i:i + 3] for i in range(0, len(rgb), 3)]
    colors = len(set(px))
    black = sum(1 for p in px if p == b"\x00\x00\x00") / len(px)
    return colors, black


def main():
    ap = argparse.ArgumentParser()
    ap.add_argument("kind", choices=["iso", "disk"])
    ap.add_argument("image")
    ap.add_argument("--wait", type=int, default=40, help="起動を待つ秒数")
    ap.add_argument("--keep", help="スクリーンショット(PNG)を残すディレクトリ")
    a = ap.parse_args()

    tmp = tempfile.mkdtemp()
    sock = os.path.join(tmp, "mon.sock")
    vars_ = os.path.join(tmp, "vars.fd")
    shutil.copy(OVMF_VARS, vars_)
    cmd = ["qemu-system-x86_64", "-m", "1G", "-cpu", "qemu64", "-display", "none", "-vga", "std",
           "-drive", f"if=pflash,format=raw,readonly=on,file={OVMF_CODE}",
           "-drive", f"if=pflash,format=raw,file={vars_}",
           "-device", "nec-usb-xhci,id=xhci", "-device", "usb-mouse", "-device", "usb-kbd",
           "-monitor", f"unix:{sock},server,nowait"]
    if a.kind == "iso":
        cmd += ["-drive", f"format=raw,media=cdrom,readonly=on,file={a.image}"]
    else:
        cmd += ["-drive", f"file={a.image},if=none,id=d0,format=raw",
                "-device", "nvme,drive=d0,serial=xinos0,bootindex=0"]
    q = subprocess.Popen(cmd, stdout=subprocess.DEVNULL, stderr=subprocess.DEVNULL)
    try:
        for _ in range(50):
            if os.path.exists(sock):
                break
            time.sleep(0.1)
        mon = socket.socket(socket.AF_UNIX)
        mon.connect(sock)
        mon.settimeout(5)
        try:
            mon.recv(4096)
        except OSError:
            pass

        def shot(name):
            ppm = os.path.join(tmp, name + ".ppm")
            mon.sendall(f"screendump {ppm}\n".encode())
            time.sleep(1)
            w, h, rgb = read_ppm(ppm)
            if a.keep:
                os.makedirs(a.keep, exist_ok=True)
                write_png(os.path.join(a.keep, name + ".png"), w, h, rgb)
            return stats(rgb)

        time.sleep(a.wait)
        colors, black = shot("boot")
        print(f"画面: 色数={colors} 黒の割合={black:.0%}")
        ok = colors >= 20 and black < 0.9
        print("OK: 画面が描画されています" if ok else "NG: 画面が真っ暗、または描画されていません")
        return 0 if ok else 1
    finally:
        q.kill()
        q.wait()
        shutil.rmtree(tmp, ignore_errors=True)


if __name__ == "__main__":
    sys.exit(main())
