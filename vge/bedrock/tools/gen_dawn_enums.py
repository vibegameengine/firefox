import argparse
import re
from pathlib import Path


def webidl_enums(text):
    enums = {}
    for match in re.finditer(r"enum\s+(\w+)\s*\{([^}]*)\}", text):
        body = re.sub(r"//[^\n]*", "", match.group(2))
        values = re.findall(r'"([^"]*)"', body)
        enums[match.group(1)] = values
    return enums


def dawn_enums(text):
    enums = {}
    for match in re.finditer(r"typedef enum (WGPU\w+) \{([^}]*)\}", text, re.S):
        values = re.findall(r"\b(WGPU\w+?)_(\w+)\s*=", match.group(2))
        enums[match.group(1)] = {value: f"{prefix}_{value}" for prefix, value in values}
    return enums


def gecko_identifier(value):
    name = value.replace("-", "_")
    name = name[0].upper() + name[1:]
    if name[0].isdigit():
        name = "_" + name
    return name


def normalized(text):
    return re.sub(r"[^a-z0-9]", "", text.lower())


def main():
    parser = argparse.ArgumentParser()
    parser.add_argument("--webidl", default="<gecko-src>/dom/webidl/WebGPU.webidl")
    parser.add_argument("--webgpu-h", default="<dawn-dist>/Inc/dawn/webgpu.h")
    parser.add_argument("--out", default="<gecko-src>/vge/bedrock/webgpu/VgeDawnEnums.h")
    args = parser.parse_args()

    idl = webidl_enums(Path(args.webidl).read_text(encoding="utf-8"))
    dawn = dawn_enums(Path(args.webgpu_h).read_text(encoding="utf-8"))

    lines = [
        "#ifndef VGE_WEBGPU_VGEDAWNENUMS_H_",
        "#define VGE_WEBGPU_VGEDAWNENUMS_H_",
        "",
        '#include "dawn/webgpu.h"',
        '#include "mozilla/dom/WebGPUBinding.h"',
        "",
        "namespace vge::webgpu {",
        "",
    ]
    missing = []
    for name, values in sorted(idl.items()):
        dawn_name = "W" + name
        if dawn_name not in dawn:
            missing.append(f"enum {name}: no {dawn_name}")
            continue
        table = {normalized(value): full for value, full in dawn[dawn_name].items()}
        cases = []
        for value in values:
            target = table.get(normalized(value))
            if not target:
                missing.append(f"{name}.{value}")
                continue
            cases.append(f"    case mozilla::dom::{name}::{gecko_identifier(value)}:\n      return {target};")
        lines.append(f"inline {dawn_name} ToDawn(mozilla::dom::{name} aValue) {{")
        lines.append("  switch (aValue) {")
        lines.extend(cases)
        lines.append("  }")
        lines.append(f"  return static_cast<{dawn_name}>(0);")
        lines.append("}")
        lines.append("")
    lines += ["}", "", "#endif", ""]
    Path(args.out).write_text("\n".join(lines), encoding="utf-8")
    print(f"enums {len(idl)} written, missing {len(missing)}")
    for entry in missing:
        print("missing", entry)


if __name__ == "__main__":
    main()
