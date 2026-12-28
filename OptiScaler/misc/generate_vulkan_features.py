#!/usr/bin/env python3
"""Writes VulkanFeatures.inc, the table of all Vulkan device features by name, from Khronos' vk.xml.

Needed again when plugins want features of an extension that is newer than the table. The table is in the repository:

    OptiScaler/misc/generate_vulkan_features.py [/path/to/vk.xml]

The one in external/vulkan/registry may be older than the table.

It has numbers instead of names from vulkan_core.h, so it can be newer than the headers a build uses.
"""

import pathlib
import sys
import xml.etree.ElementTree as ET

OUT = pathlib.Path(__file__).resolve().parent / "VulkanFeatures.inc"
CORE = "VkPhysicalDeviceFeatures"  # the only one without sType, inside of VkPhysicalDeviceFeatures2
CORE_TYPE = "VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_FEATURES_2"


def for_vulkan(element, attribute="api"):
    apis = element.get(attribute)
    return apis is None or "vulkan" in apis.split(",")


def structure_types(registry):
    """The values of VkStructureType, the ones of extensions are calculated from the extension's number."""
    values = {}
    for enum in registry.iterfind("enums[@name='VkStructureType']/enum"):
        if enum.get("value"):
            values[enum.get("name")] = int(enum.get("value"), 0)
    blocks = [(f, None) for f in registry.iterfind("feature") if for_vulkan(f)]
    blocks += [(e, e.get("number")) for e in registry.iterfind("extensions/extension") if for_vulkan(e, "supported")]
    for block, number in blocks:
        for enum in block.iterfind("require/enum[@extends='VkStructureType']"):
            if not for_vulkan(enum) or enum.get("alias"):
                continue
            if enum.get("value"):
                values[enum.get("name")] = int(enum.get("value"), 0)
            elif enum.get("offset"):
                extension = int(enum.get("extnumber") or number)
                value = 1000000000 + (extension - 1) * 1000 + int(enum.get("offset"))
                values[enum.get("name")] = -value if enum.get("dir") == "-" else value
    return values


def main():
    path = sys.argv[1] if len(sys.argv) > 1 else "/usr/share/vulkan/registry/vk.xml"
    registry = ET.parse(path).getroot()
    types = structure_types(registry)

    structs = {}  # name: (sType, [(member, "Struct::member" that a combined struct like Vulkan12Features repeats)])
    aliases = {}
    for struct in registry.iterfind("types/type[@category='struct']"):
        name = struct.get("name")
        if struct.get("alias"):
            aliases[name] = struct.get("alias")
            continue
        extends = (struct.get("structextends") or "").split(",")
        if name != CORE and not {"VkPhysicalDeviceFeatures2", "VkDeviceCreateInfo"} <= set(extends):
            continue
        members = [m for m in struct.iterfind("member") if for_vulkan(m)]
        s_type = CORE_TYPE
        if name != CORE:
            s_type = members[0].get("values")
            assert [m.find("name").text for m in members[:2]] == ["sType", "pNext"], name
            members = members[2:]
        if s_type not in types:
            print(f"skipped {name}: no value for {s_type}")
            continue
        # VulkanRequirements.cpp calculates offsets from the index
        assert members and all(m.find("type").text == "VkBool32" and m.find("enum") is None for m in members), name
        structs[name] = (types[s_type], [(m.find("name").text, m.find("name").get("alias")) for m in members])

    names = sorted(structs)
    combined = {}
    for name in names:
        if not (name.startswith("VkPhysicalDeviceVulkan1") and name.endswith("Features")):
            continue
        for index, (member, alias) in enumerate(structs[name][1]):
            if alias is None or "::" not in alias:  # the extension it comes from has no struct for it
                print(f"only in {name}: {member}")
                continue
            struct, original = alias.split("::")
            struct = aliases.get(struct, struct)
            assert original in [m for m, _ in structs[struct][1]], alias
            assert (struct, original) not in combined, alias
            combined[struct, original] = (names.index(name), index)

    version = next(t for t in registry.iterfind("types/type[@category='define']")
                   if t.findtext("name") == "VK_HEADER_VERSION" and for_vulkan(t)).find("name").tail.strip()
    lines = [
        "// SPDX-License-Identifier: MIT",
        "// Copyright 2015-2026 The Khronos Group Inc.",
        f"// Written by generate_vulkan_features.py from vk.xml of version 1.4.{version}, don't edit",
        "",
        "// Name, sType, first member, number of members",
        "constexpr VulkanFeatureStruct kStructs[] = {",
    ]
    first = 0
    for name in names:
        s_type, members = structs[name]
        lines.append(f'    {{ "{name}", {s_type}, {first}, {len(members)} }},')
        first += len(members)
    lines += ["};", "", "// Name, the combined struct (VkPhysicalDeviceVulkan12Features...) that has it as well or -1, its index in there",
              "constexpr Member kMembers[] = {"]
    for name in names:
        lines.append(f"    // {name}")
        for member, _ in structs[name][1]:
            struct, index = combined.get((name, member), (-1, 0))
            lines.append(f'    {{ "{member}", {struct}, {index} }},')
    lines += ["};", "", "// Other names of the structs, mostly from before they were promoted", "constexpr Alias kAliases[] = {"]
    for alias in sorted(aliases):
        if aliases[alias] in structs:
            lines.append(f'    {{ "{alias}", {names.index(aliases[alias])} }},')
    lines += ["};", ""]
    OUT.write_text("\n".join(lines))
    print(f"{len(names)} structs, {first} features, {len(combined)} of them in a combined struct")


main()
