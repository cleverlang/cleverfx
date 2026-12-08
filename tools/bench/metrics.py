"""PSNR and SSIM between two images via ffmpeg's psnr/ssim filters (no numpy needed)."""

import re
import subprocess


def compare(image, reference):
    out = subprocess.run(
        ["ffmpeg", "-hide_banner", "-nostats", "-i", str(image), "-i", str(reference),
         "-lavfi", "[0:v]format=rgb24,split[a0][a1];[1:v]format=rgb24,split[b0][b1];[a0][b0]psnr;[a1][b1]ssim",
         "-f", "null", "-"], capture_output=True, text=True, check=True).stderr
    psnr = re.search(r"PSNR .*average:([0-9.]+|inf)", out)
    ssim = re.search(r"SSIM .*All:([0-9.]+)", out)
    return {"psnr": float(psnr.group(1)) if psnr else None, "ssim": float(ssim.group(1)) if ssim else None}


if __name__ == "__main__":
    import sys, json
    print(json.dumps(compare(sys.argv[1], sys.argv[2])))
