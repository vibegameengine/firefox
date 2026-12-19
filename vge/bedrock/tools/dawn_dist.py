import argparse
import shutil
from pathlib import Path

LIBS = [
    "obj/src/dawn/native/dawn_native_static.lib",
    "obj/src/dawn/wire/dawn_wire_static.lib",
    "obj/src/dawn/platform/dawn_platform_static.lib",
    "obj/src/dawn/dawn_proc_static.lib",
]


def copy_tree(source, target):
    if target.exists():
        shutil.rmtree(target)
    shutil.copytree(source, target)


def main():
    parser = argparse.ArgumentParser()
    parser.add_argument("--dawn", default="<dawn-src>")
    parser.add_argument("--out", default="out/vge")
    parser.add_argument("--dist", default="<dawn-dist>")
    args = parser.parse_args()

    dawn = Path(args.dawn)
    out = dawn / args.out
    dist = Path(args.dist)
    (dist / "Lib").mkdir(parents=True, exist_ok=True)
    (dist / "Bin").mkdir(parents=True, exist_ok=True)

    copy_tree(dawn / "include", dist / "Inc")
    for generated in (out / "gen" / "include").iterdir():
        target = dist / "Inc" / generated.name
        if generated.is_dir():
            shutil.copytree(generated, target, dirs_exist_ok=True)
        else:
            shutil.copy2(generated, target)

    for lib in LIBS:
        shutil.copy2(out / lib, dist / "Lib" / Path(lib).name)
    shutil.copy2(out / "dxcompiler.dll", dist / "Bin" / "dxcompiler.dll")
    print(dist)


if __name__ == "__main__":
    main()
