"""Remove the Pura 70 camera cutout from display_manager_config.xml (the S8+ screen has none)."""
import re

CFGS = {
    "sys_prod": "etc/window/resources/display_manager_config.xml",
    "system": "system/etc/window/resources/display_manager_config.xml",
}


def edit_partition(name, tree, ctx):
    rel = CFGS.get(name)
    if not rel or not tree.exists(rel):
        if rel:
            ctx.warn("  %s not in %s: cutout unchanged" % (rel, name))
        return
    s = tree.read(rel).decode("utf-8")
    new = re.sub(r"[ \t]*<cutoutArea>[^<]*</cutoutArea>\s*\n", "", s)
    new = re.sub(r"<defaultDisplayCutoutPath>[^<]*</defaultDisplayCutoutPath>",
                 "<defaultDisplayCutoutPath></defaultDisplayCutoutPath>", new)
    if new != s:
        tree.write(rel, new.encode("utf-8"))
        ctx.info("  %s/%s: camera cutout removed" % (name, rel))
