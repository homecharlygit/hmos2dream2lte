"""blue_host (chip_prod/etc/init/hdf_devhost.cfg) needs CAP_NET_ADMIN + CAP_NET_RAW to bind the HCI user channel."""
import json

CFG = "etc/init/hdf_devhost.cfg"


def edit_partition(name, tree, ctx):
    if name != "chip_prod" or not tree.exists(CFG):
        ctx.warn("  %s not in %s: blue_host capabilities unchanged" % (CFG, name))
        return
    d = json.loads(tree.read(CFG).decode("utf-8"))
    for s in d.get("services", []):
        if s.get("name") == "blue_host":
            caps = s.setdefault("caps", [])
            for c in ("NET_ADMIN", "NET_RAW"):
                if c not in caps:
                    caps.append(c)
            ctx.info("  blue_host caps: %s" % ", ".join(caps))
    tree.write(CFG, (json.dumps(d, indent=4) + "\n").encode("utf-8"))
