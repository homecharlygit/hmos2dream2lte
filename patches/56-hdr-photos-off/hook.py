"""Turn off HDR photo display: const.display.hdr_picture_support=false in sys_prod's hw_defaults.para."""
import re

REL = "etc/param/hw_defaults.para"
KEY = "const.display.hdr_picture_support"


def edit_partition(name, tree, ctx):
    if name != "sys_prod":
        return
    if not tree.exists(REL):
        ctx.warn("  %s not in sys_prod: HDR photos unchanged" % REL)
        return
    text = tree.read(REL).decode("utf-8")
    pat = re.compile(r"^%s=.*$" % re.escape(KEY), re.M)
    if pat.search(text):
        text = pat.sub("%s=false" % KEY, text)
    else:
        text = text.rstrip("\n") + "\n%s=false\n" % KEY
    tree.write(REL, text.encode("utf-8"))
    ctx.info("  sys_prod/%s: %s=false" % (REL, KEY))
