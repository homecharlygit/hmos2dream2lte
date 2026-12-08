"""Raise the boot sound: re-encode the audio track of the boot video (+12 dB, limiter at -1 dB), copy the video."""
import os
import shutil
import subprocess
import tempfile

REL = "etc/bootanimation/cust_bootvideo.mp4"
GAIN_DB = 12


def edit_partition(name, tree, ctx):
    if name != "sys_prod":
        return
    if not tree.exists(REL):
        ctx.warn("  %s not in sys_prod: boot sound unchanged" % REL)
        return
    if not shutil.which("ffmpeg"):
        ctx.warn("  ffmpeg not found: boot sound unchanged")
        return
    with tempfile.TemporaryDirectory() as tmp:
        src = os.path.join(tmp, "in.mp4")
        dst = os.path.join(tmp, "out.mp4")
        with open(src, "wb") as fh:
            fh.write(tree.read(REL))
        cmd = ["ffmpeg", "-v", "error", "-y", "-i", src, "-map", "0", "-map_metadata", "0",
               "-c:v", "copy", "-c:a", "aac", "-b:a", "320k",
               "-af", "volume=%ddB,alimiter=limit=0.89:level=false" % GAIN_DB,
               "-movflags", "+faststart", dst]
        r = subprocess.run(cmd, capture_output=True, text=True)
        if r.returncode != 0 or not os.path.isfile(dst):
            ctx.warn("  ffmpeg failed (%s): boot sound unchanged" % r.stderr.strip()[-200:])
            return
        with open(dst, "rb") as fh:
            tree.write(REL, fh.read())
    ctx.info("  sys_prod/%s: audio +%d dB" % (REL, GAIN_DB))
