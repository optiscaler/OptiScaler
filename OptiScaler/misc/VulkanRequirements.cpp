#include "pch.h"
#include "VulkanRequirements.h"

#include <algorithm>
#include <charconv>

namespace VulkanFeatures
{
namespace
{
struct Member
{
    const char* name;
    int32_t combined;
    uint32_t combined_index;
};
struct Alias
{
    const char* name;
    uint32_t structure;
};
#include "VulkanFeatures.inc"

std::string_view trim(std::string_view s)
{
    const auto first = s.find_first_not_of(" \t\r");
    return first == s.npos ? std::string_view {} : s.substr(first, s.find_last_not_of(" \t\r") - first + 1);
}

// Not tolower, the game may have set a locale
bool same(std::string_view a, std::string_view b)
{
    const auto lower = [](char c) { return c >= 'A' && c <= 'Z' ? char(c + 'a' - 'A') : c; };
    return std::ranges::equal(a, b, {}, lower, lower);
}

// Calls it with the text up to each separator
template <typename F> void split(std::string_view text, char separator, F&& each)
{
    while (true)
    {
        const auto end = text.find(separator);
        each(trim(text.substr(0, end)));
        if (end == text.npos)
            return;
        text.remove_prefix(end + 1);
    }
}

void add_error(VulkanRequirements& set, std::string_view what, std::string_view value)
{
    if (!set.error.empty())
        set.error += ", ";
    set.error.append(what).append(" ").append(value);
}

void add_extensions(VulkanRequirements& set, std::vector<std::string>& list, std::string_view value)
{
    split(value, ',',
          [&](std::string_view name)
          {
              if (name.empty()) // a comma at the end
                  return;
              const bool valid = name.starts_with("VK_") && name.size() < VK_MAX_EXTENSION_NAME_SIZE &&
                                 name.find_first_not_of(
                                     "ABCDEFGHIJKLMNOPQRSTUVWXYZabcdefghijklmnopqrstuvwxyz0123456789_") == name.npos;
              if (!valid)
                  add_error(set, "invalid extension", name);
              else if (std::ranges::find(list, name) == list.end())
                  list.emplace_back(name);
          });
}

void add_features(VulkanRequirements& set, std::string_view value)
{
    split(value, ',',
          [&](std::string_view name)
          {
              if (name.empty())
                  return;
              const auto feature = find_vulkan_feature(name);
              if (!feature)
                  add_error(set, "unknown feature", name);
              else if (std::ranges::find(set.features, *feature) == set.features.end())
                  set.features.push_back(*feature);
          });
}

void set_api_version(VulkanRequirements& set, std::string_view value)
{
    uint32_t major = 0, minor = 0;
    const char* const end = value.data() + value.size();
    auto result = std::from_chars(value.data(), end, major);
    if (result.ec == std::errc() && result.ptr != end && *result.ptr == '.')
        result = std::from_chars(result.ptr + 1, end, minor);
    else
        result.ec = std::errc::invalid_argument;
    if (result.ec != std::errc() || result.ptr != end || major != 1 || minor > 0x3ff) // it has 10 bits
        add_error(set, "invalid ApiVersion", value);
    else
        set.api_version = std::max(set.api_version, VK_MAKE_API_VERSION(0, major, minor, 0));
}
} // namespace

size_t VulkanFeatureStruct::size() const
{
    const size_t end = offset(member_count), align = alignof(VkBaseOutStructure);
    return (end + align - 1) / align * align;
}

std::string VulkanFeature::name() const
{
    return std::string(structure->name) + "::" + kMembers[structure->first_member + index].name;
}

std::optional<VulkanFeature> find_vulkan_feature(std::string_view name)
{
    const auto colons = name.find("::");
    if (colons == name.npos)
        return std::nullopt;
    const auto struct_name = name.substr(0, colons), member_name = name.substr(colons + 2);

    const auto* structure = std::ranges::find(kStructs, struct_name, &VulkanFeatureStruct::name);
    if (structure == std::end(kStructs))
    {
        const auto* alias = std::ranges::find(kAliases, struct_name, &Alias::name);
        if (alias == std::end(kAliases))
            return std::nullopt;
        structure = &kStructs[alias->structure];
    }

    for (uint32_t i = 0; i < structure->member_count; i++)
    {
        const auto& member = kMembers[structure->first_member + i];
        if (member_name != member.name)
            continue;
        if (member.combined >= 0)
            return VulkanFeature { structure, i, &kStructs[member.combined], member.combined_index };

        // Of a combined struct: the separate one it stands for
        for (const auto& separate : kStructs)
            for (uint32_t j = 0; j < separate.member_count; j++)
                if (const auto& other = kMembers[separate.first_member + j];
                    other.combined == structure - kStructs && other.combined_index == i)
                    return VulkanFeature { &separate, j, structure, i };
        return VulkanFeature { structure, i };
    }
    return std::nullopt;
}

void for_each_vulkan_feature(const std::function<void(const VulkanFeature&)>& each)
{
    for (const auto& structure : kStructs)
        for (uint32_t i = 0; i < structure.member_count; i++)
            if (const auto& member = kMembers[structure.first_member + i]; member.combined >= 0)
                each({ &structure, i, &kStructs[member.combined], member.combined_index });
            else if (const bool separate = std::ranges::any_of(
                         kMembers, [&](const Member& other)
                         { return other.combined == &structure - kStructs && other.combined_index == i; });
                     !separate) // otherwise it comes with the other struct
                each({ &structure, i });
}

std::vector<VulkanRequirements> parse_vulkan_requirements(std::string_view text)
{
    std::vector<VulkanRequirements> sets;
    const auto open = [&](std::string_view name)
    {
        const auto it = std::ranges::find_if(sets, [&](const auto& set) { return same(set.name, name); });
        if (it != sets.end())
            return size_t(it - sets.begin());
        sets.emplace_back().name = name;
        return sets.size() - 1;
    };

    if (text.starts_with("\xef\xbb\xbf")) // Notepad's
        text.remove_prefix(3);
    std::optional<size_t> current;
    split(text, '\n',
          [&](std::string_view line)
          {
              if (line.empty() || line[0] == ';' || line[0] == '#')
                  return;
              if (line[0] == '[')
              {
                  const auto name = line.back() == ']' ? trim(line.substr(1, line.size() - 2)) : std::string_view {};
                  current = open(name);
                  if (name.empty())
                      add_error(sets[*current], "invalid section", line);
                  return;
              }
              if (!current)
              {
                  current = open({});
                  add_error(sets[*current], "outside of a section:", line);
                  return;
              }

              auto& set = sets[*current];
              const auto equals = line.find('=');
              const auto key = trim(line.substr(0, equals));
              const auto value = equals == line.npos ? std::string_view {} : trim(line.substr(equals + 1));
              if (equals == line.npos)
                  add_error(set, "invalid line", line);
              else if (same(key, "ApiVersion"))
                  set_api_version(set, value);
              else if (same(key, "InstanceExtensions"))
                  add_extensions(set, set.instance_extensions, value);
              else if (same(key, "DeviceExtensions"))
                  add_extensions(set, set.device_extensions, value);
              else if (same(key, "Features"))
                  add_features(set, value);
              else
                  add_error(set, "unknown key", key); // of a newer version, so it needs something we don't give it
          });
    return sets;
}
} // namespace VulkanFeatures
