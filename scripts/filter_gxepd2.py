import glob
import os
import re

Import("env")

# GxEPD2 has one self-contained .cpp per panel (file name == class name), but only the
# panel selected by DISPLAY_TYPE is used. Skip the others. If the panel cannot be
# determined, everything is compiled as before.

def find_driver(display_cpp, display_type):
    """Return the driver class used in the DISPLAY_ID block of display.cpp"""
    block = re.search(
        r"^#(?:el)?if DISPLAY_ID == DT_%s\s*$(.*?)^#(?:elif|else|endif)" % re.escape(display_type),
        display_cpp,
        re.M | re.S,
    )
    if block:
        drivers = set(re.findall(r"\b(GxEPD2_\w+)::HEIGHT", block.group(1)))
        return drivers.pop() if len(drivers) == 1 else None
    return None


def setup(env):
    defines = env.ParseFlags(env.get("BUILD_FLAGS", []))["CPPDEFINES"]
    display_types = [d[1] for d in defines if isinstance(d, (list, tuple)) and d[0] == "DISPLAY_TYPE"]
    if not display_types:
        return
    display_type = display_types[-1]  # the last -D wins, same as in the compiler
    with open(os.path.join(env.subst("$PROJECT_SRC_DIR"), "display.cpp"), encoding="utf-8") as f:
        driver = find_driver(f.read(), display_type)
    if not driver:
        print("GxEPD2 filter: no single driver for %s, compiling all" % display_type)
        return
    lib_dirs = (env.subst("$PROJECT_LIBDEPS_DIR/$PIOENV"), env.subst("$PROJECT_DIR/lib"))
    if not any(glob.glob(os.path.join(d, "GxEPD2*", "src", "*", driver + ".cpp")) for d in lib_dirs):
        print("GxEPD2 filter: %s.cpp not found, compiling all" % driver)
        return
    print("GxEPD2 filter: compiling only %s" % driver)

    def keep_used_driver(node):
        return node if node.srcnode().name == driver + ".cpp" else None

    # Panel drivers are in subfolders of src/ (GxEPD2_EPD.cpp in src/ is always compiled)
    env.AddBuildMiddleware(keep_used_driver, "*/GxEPD2*/src/*/*.cpp")


setup(env)
