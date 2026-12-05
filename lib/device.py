"""Device description (devices/<name>/device.json): partition names, image storage, boot image and kernel
command line. Everything that used to be hard-coded for sweet lives here."""
import json
import os

from .util import REPO, die

DEVICE_DIR = os.path.join(REPO, "devices")


class Device:
    def __init__(self, name):
        path = os.path.join(DEVICE_DIR, name, "device.json")
        if not os.path.isfile(path):
            known = sorted(d for d in os.listdir(DEVICE_DIR) if os.path.isfile(os.path.join(DEVICE_DIR, d, "device.json")))
            die("unknown device '%s' (known: %s)" % (name, ", ".join(known) or "none"))
        with open(path) as fh:
            self.data = json.load(fh)
        d = self.data
        self.name = d["name"]
        self.title = d.get("title", self.name)
        self.hardware = d["hardware"]
        st = d["storage"]
        # "loop": images as files in a host partition; "partitions": one GPT partition per image, <prefix><NAME>,
        # carved out of the end of storage.shrink (src/repart/hmos-gpt.c, the repartition TWRP zip)
        self.storage_mode = st.get("mode", "loop")
        self.fs = st.get("fs", "ext4")                    # filesystem of the HarmonyOS partition images
        self.host_partition = st.get("host_partition")
        self.host_fs = st.get("host_fs", "ext4")
        self.image_dir = st.get("dir", "hmosimg")
        self.headroom_pct = st.get("headroom_pct", 8)
        self.slack_mb = st.get("slack_mb", 64)
        self.part_prefix = st.get("prefix", "HMOS_")
        self.part_sizes = st.get("sizes_mib", {})          # ordered: the GPT gets them in this order
        self.shrink = st.get("shrink", {})                 # {"name": "USERDATA", "start": <first sector>}
        if self.storage_mode not in ("loop", "partitions"):
            die("device %s: storage.mode '%s' is not implemented (loop, partitions)" % (self.name, self.storage_mode))
        if self.storage_mode == "partitions" and not (self.part_sizes and self.shrink.get("name")):
            die("device %s: storage.mode partitions needs storage.sizes_mib and storage.shrink" % self.name)
        if self.fs not in ("ext4", "erofs"):
            die("device %s: storage.fs must be ext4 or erofs" % self.name)
        if self.fs == "erofs":
            self.erofs_note = "the device kernel must have EROFS (4.9 needs a backport)"
        self.parts = d.get("partitions", {})
        self.byname_dir = d.get("by_name_dir", "/dev/block/by-name")
        self.boot = d.get("boot", {})
        self.cmdline_extra = d.get("cmdline_extra", "")
        # images inside USERDATA: the host is HarmonyOS's /data too (preinit mounts it rw, no fsck on /data)
        self.host_is_data = (self.storage_mode == "loop" and bool(self.host_partition)
                             and self.host_partition == self.part_name("userdata"))
        self.kernel_cmdline = d.get("kernel_cmdline", "")   # built into the kernel (mainline: CMDLINE_FORCE)

    def part_name(self, key):
        v = self.parts.get(key)
        return v["name"] if isinstance(v, dict) else v

    def image_partition(self, part):
        """GPT name of the partition that receives <part>.img (partitions mode)."""
        return self.part_prefix + part.upper()

    def gpt_args(self):
        """hmos-gpt check/apply arguments: <LAST>:<START> NAME:MiB ..."""
        if self.shrink.get("start") is None:
            die("devices/%s/device.json: storage.shrink.start is not set. Read the first sector of %s with "
                "DEVICE=%s scripts/flash.sh gpt (phone in TWRP) and fill it in"
                % (self.name, self.shrink["name"], self.name))
        return ["%s:%d" % (self.shrink["name"], self.shrink["start"])] + \
               ["%s:%d" % (self.image_partition(p), mib) for p, mib in self.part_sizes.items()]

    def kernel_cmdline_extra(self):
        """hmos-preinit parameters that describe where the images are, then the generic options."""
        if self.storage_mode == "partitions":
            extra = ["hardware=" + self.hardware,
                     "hmos.partprefix=" + self.part_prefix,
                     "hmos.imgfs=" + self.fs,
                     "hmos.logpart=" + (self.part_name("cache") or "cache")]
            return " ".join(extra + [self.cmdline_extra]).strip()
        extra = ["hardware=" + self.hardware,
                 "hmos.imgpart=" + self.host_partition,
                 "hmos.imgdir=" + self.image_dir,
                 "hmos.imgfs=" + self.fs,
                 "hmos.imghostfs=" + self.host_fs,
                 "hmos.imghostrw=" + ("1" if self.host_is_data else "0"),
                 "hmos.logpart=" + (self.part_name("cache") or "cache")]
        return " ".join(extra + [self.cmdline_extra]).strip()

    def fstab(self):
        """Second-stage fstab (/vendor/etc/fstab.<hardware>)."""
        lines = ["# fstab for HarmonyOS userspace on %s - second stage" % self.title,
                 "# system/vendor/sys_prod/chip_prod/cust/patch come from the first stage (/etc/fstab.required),",
                 "# written by hmos-preinit (loop-mounted image files or %s* partitions)." % self.part_prefix,
                 "# <src>  <mnt_point>  <type>  <mnt_flags and options>  <fs_mgr_flags>"]
        ud = self.parts.get("userdata")
        if ud:
            # no "check" when the images live in USERDATA: it is already mounted (by hmos-preinit) at this point
            lines.append("%s/%s /data %s noatime,nosuid,nodev,discard wait,%snofail"
                         % (self.byname_dir, ud["name"], ud.get("fs", "ext4"), "" if self.host_is_data else "check,"))
        c = self.parts.get("cache")
        if c:
            lines.append("%s/%s %s %s rw,nosuid,nodev,noatime wait,nofail"
                         % (self.byname_dir, c["name"], c.get("mount", "/log"), c.get("fs", "ext4")))
        return "\n".join(lines) + "\n"
