#include "ue_camera_core.h"

#include <algorithm>
#include <cmath>
#include <cstdio>
#include <cstring>
#include <unordered_set>

namespace uecam
{

namespace
{

bool IEquals(const std::string& a, const char* b)
{
    size_t n = std::strlen(b);
    if (a.size() != n)
        return false;
    for (size_t i = 0; i < n; i++)
    {
        char x = a[i], y = b[i];
        if (x >= 'A' && x <= 'Z')
            x = char(x - 'A' + 'a');
        if (y >= 'A' && y <= 'Z')
            y = char(y - 'A' + 'a');
        if (x != y)
            return false;
    }
    return true;
}

std::string Lower(std::string s)
{
    for (auto& c : s)
        if (c >= 'A' && c <= 'Z')
            c = char(c - 'A' + 'a');
    return s;
}

bool Printable(const std::string& s)
{
    if (s.empty())
        return false;
    for (unsigned char c : s)
        if (c < 0x20 || c > 0x7e)
            return false;
    return true;
}

void Log(std::string* log, const std::string& s)
{
    if (log)
        *log += s + "\n";
}

std::string Hex(uint64_t v)
{
    char b[32];
    std::snprintf(b, sizeof(b), "0x%llx", (unsigned long long) v);
    return b;
}

} // namespace

// ================================================================================================ names
bool Names::Get(uint32_t index, std::string& out) const
{
    auto it = cache.find(index);
    if (it != cache.end())
    {
        out = it->second;
        return !out.empty();
    }

    std::string s;

    if (layout.kind == NameLayout::Kind::Pool)
    {
        uint32_t block = index >> layout.blockBits;
        uint32_t offset = (index & ((1u << layout.blockBits) - 1)) * layout.stride;
        Addr blockPtr = block < 8192 ? mem.Ptr(layout.address + layout.blocksOffset + 8ull * block) : 0;
        uint16_t header = 0;

        if (blockPtr && mem.Get(blockPtr + offset + layout.headerOffset, header))
        {
            bool wide = header & 1;
            uint32_t len = header >> layout.lenShift;

            if (len > 0 && len <= 1024)
            {
                Addr chars = blockPtr + offset + layout.headerOffset + 2;

                if (wide)
                {
                    std::vector<uint16_t> w(len);
                    if (mem.Read(chars, w.data(), len * 2))
                        for (auto c : w)
                            s.push_back(c < 0x80 ? char(c) : '?');
                }
                else
                {
                    s.resize(len);
                    if (!mem.Read(chars, s.data(), len))
                        s.clear();
                }
            }
        }
    }
    else if (layout.kind == NameLayout::Kind::Array)
    {
        uint32_t chunk = index / layout.chunkSize;
        uint32_t within = index % layout.chunkSize;
        Addr chunkPtr = chunk < 128 ? mem.Ptr(layout.address + 8ull * chunk) : 0;
        Addr entry = chunkPtr ? mem.Ptr(chunkPtr + 8ull * within) : 0;
        int32_t entryIndex = entry ? mem.I32(entry + layout.entryIndexOffset) : -1;

        if (entry && entryIndex >= 0 && uint32_t(entryIndex >> 1) == index)
        {
            bool wide = entryIndex & 1;
            Addr chars = entry + layout.entryNameOffset;

            for (uint32_t i = 0; i < 1024; i++)
            {
                uint16_t c = 0;
                if (wide ? !mem.Get(chars + 2 * i, c) : !mem.Read(chars + i, &c, 1))
                {
                    s.clear();
                    break;
                }
                if (c == 0)
                    break;
                s.push_back(c < 0x80 ? char(c) : '?');
            }
        }
    }

    cache[index] = s;
    out = s;
    return !s.empty();
}

// FNamePool: { FRWLock Lock; uint32 CurrentBlock; uint32 CurrentByteCursor; uint8* Blocks[8192]; ... }
// Block 0 starts with the hardcoded names "None", "ByteProperty", ... so a writable qword that points to an entry
// "None" followed by an entry "ByteProperty" is Blocks[0]. The header layout (where Len sits) is taken from them.
std::vector<NameLayout> FindNamePools(const Mem& mem, const std::vector<Range>& data)
{
    std::vector<NameLayout> found;
    for (const auto& r : data)
    {
        for (Addr a = (r.begin + 7) & ~7ull; a + 8 <= r.end; a += 8)
        {
            Addr block0 = mem.Ptr(a);
            if (!block0)
                continue;

            uint8_t buf[48];
            if (!mem.Read(block0, buf, sizeof(buf)))
                continue;

            for (uint32_t headerOffset : { 0u, 4u })
            {
                uint32_t stringOffset = headerOffset + 2;
                if (std::memcmp(buf + stringOffset, "None", 4) != 0)
                    continue;

                uint32_t stride = headerOffset == 0 ? 2 : 4;
                uint32_t next = (stringOffset + 4 + stride - 1) & ~(stride - 1);
                if (next + stringOffset + 12 > sizeof(buf) ||
                    std::memcmp(buf + next + stringOffset, "ByteProperty", 12) != 0)
                    continue;

                uint16_t h0, h1;
                std::memcpy(&h0, buf + headerOffset, 2);
                std::memcpy(&h1, buf + next + headerOffset, 2);

                int shift = -1;
                for (int s = 0; s < 16; s++)
                    if ((h0 >> s) == 4 && (h1 >> s) == 12)
                    {
                        shift = s;
                        break;
                    }
                if (shift < 0 || (h0 & 1) || (h1 & 1))
                    continue;

                const Addr pool = a - 0x10;

                // CurrentBlock: the number of allocated blocks - 1. Blocks up to it are set, the one after is not.
                for (uint32_t cbOffset : { 0x8u, 0x0u, 0x4u, 0xCu })
                {
                    uint32_t current = 0;
                    if (!mem.Get(pool + cbOffset, current) || current >= 8192)
                        continue;

                    bool ok = true;
                    for (uint32_t b = 1; b <= current && ok; b++)
                        ok = mem.Ptr(a + 8ull * b) != 0;

                    Addr after = 1;
                    ok = ok && mem.Get(a + 8ull * (current + 1), after) && after == 0;

                    // CurrentByteCursor follows CurrentBlock and stays inside a block
                    uint32_t cursor = 0;
                    ok = ok && mem.Get(pool + cbOffset + 4, cursor) && cursor > 0 && cursor <= (stride << 20);

                    if (!ok)
                        continue;

                    NameLayout l;
                    l.kind = NameLayout::Kind::Pool;
                    l.address = pool;
                    l.blocksOffset = 0x10;
                    l.currentBlockOffset = cbOffset;
                    l.stride = stride;
                    l.headerOffset = headerOffset;
                    l.lenShift = uint32_t(shift);
                    // the engine's own layout first
                    if (cbOffset == 0x8)
                        found.insert(found.begin(), l);
                    else
                        found.push_back(l);
                    break;
                }
            }
        }
    }

    return found;
}

// TNameEntryArray (before 4.23): { FNameEntry** Chunks[128]; int32 NumElements; int32 NumChunks; }, usually behind a
// pointer (GNames). FNameEntry: { int32 Index (id << 1 | bIsWide); FNameEntry* HashNext; char Name[1024]; }
std::vector<NameLayout> FindNameArrays(const Mem& mem, const std::vector<Range>& data)
{
    std::vector<NameLayout> found;
    for (const auto& r : data)
    {
        for (Addr a = (r.begin + 7) & ~7ull; a + 8 <= r.end; a += 8)
        {
            for (bool deref : { true, false })
            {
                Addr arr = deref ? mem.Ptr(a) : a;
                Addr chunk0 = arr ? mem.Ptr(arr) : 0;
                Addr e0 = chunk0 ? mem.Ptr(chunk0) : 0;
                Addr e1 = chunk0 ? mem.Ptr(chunk0 + 8) : 0;
                if (!e0 || !e1)
                    continue;

                uint8_t b0[0x30], b1[0x30];
                if (!mem.Read(e0, b0, sizeof(b0)) || !mem.Read(e1, b1, sizeof(b1)))
                    continue;

                for (uint32_t nameOffset = 4; nameOffset <= 0x18; nameOffset += 4)
                {
                    if (std::memcmp(b0 + nameOffset, "None", 5) != 0 ||
                        std::memcmp(b1 + nameOffset, "ByteProperty", 13) != 0)
                        continue;

                    int indexOffset = -1;
                    for (uint32_t o = 0; o + 4 <= nameOffset; o += 4)
                    {
                        int32_t i0, i1;
                        std::memcpy(&i0, b0 + o, 4);
                        std::memcpy(&i1, b1 + o, 4);
                        if (i0 == 0 && i1 == 2)
                        {
                            indexOffset = int(o);
                            break;
                        }
                    }

                    int32_t num = mem.I32(arr + 128 * 8);
                    int32_t chunks = mem.I32(arr + 128 * 8 + 4);
                    if (indexOffset < 0 || num < 2 || chunks != (num + 16383) / 16384)
                        continue;

                    NameLayout l;
                    l.kind = NameLayout::Kind::Array;
                    l.address = arr;
                    l.entryNameOffset = nameOffset;
                    l.entryIndexOffset = uint32_t(indexOffset);
                    found.push_back(l);
                    break;
                }
            }
        }
    }

    return found;
}

// ================================================================================================ objects
int32_t Objects::Num() const
{
    const int32_t num = mem.I32(layout.address + layout.numOffset, 0);
    return num < 0 || num > MaxObjects ? 0 : num;
}

Addr Objects::At(int32_t index) const
{
    if (index < 0 || index >= Num())
        return 0;

    Addr items = mem.Ptr(layout.address + layout.objectsOffset);
    if (!items)
        return 0;

    Addr item;
    if (layout.chunked)
    {
        Addr chunk = mem.Ptr(items + 8ull * (uint32_t(index) / layout.perChunk));
        if (!chunk)
            return 0;
        item = chunk + uint64_t(uint32_t(index) % layout.perChunk) * layout.itemSize;
    }
    else
    {
        item = items + uint64_t(index) * layout.itemSize;
    }

    return mem.Ptr(item + layout.objectOffset);
}

bool Objects::IsLive(Addr object) const
{
    if (!object)
        return false;
    int32_t index = mem.I32(object + layout.indexOffset, -1);
    return index >= 0 && At(index) == object;
}

namespace
{

struct ArrayOrder
{
    bool chunked;
    uint32_t objects, max, num, maxChunks, numChunks;
};

// Field orders seen in the wild (Dumper-7 keeps the same table): the default one and those of customised engines
constexpr ArrayOrder kOrders[] = {
    { true, 0x00, 0x10, 0x14, 0x18, 0x1C }, // UE 4.21 - 5.7
    { true, 0x00, 0x0C, 0x08, 0x14, 0x10 }, // UE 5.8 development
    { true, 0x10, 0x00, 0x04, 0x08, 0x0C }, // Back 4 Blood
    { true, 0x18, 0x10, 0x00, 0x14, 0x20 }, // MultiVersus
    { true, 0x18, 0x00, 0x14, 0x10, 0x04 }, // MindsEye
    { true, 0x10, 0x20, 0x24, 0x04, 0x08 }, // Mistfall Hunter
    { true, 0x08, 0x14, 0x10, 0x00, 0x04 }, // Phantom Blade Zero
    { false, 0x00, 0x08, 0x0C, 0, 0 },      // FFixedUObjectArray, UE 4.11 - 4.20
};

bool ValidateItems(const Mem& mem, ObjectArrayLayout& l)
{
    Objects objects(mem, l);
    const int32_t num = objects.Num();

    std::vector<int32_t> sample;
    for (int32_t i = 1; i < 200 && i < num; i++)
        sample.push_back(i);
    for (int32_t i = 0; i < 64; i++)
        sample.push_back(int32_t((uint64_t(num) * (i + 1)) / 66));

    // The object comes first in an item, or after the flags and the reference count (Phantom Blade Zero)
    for (uint32_t objectOffset : { 0x00u, 0x08u })
    {
        l.objectOffset = objectOffset;
        for (uint32_t itemSize : { 0x18u, 0x10u, 0x20u, 0x28u, 0x30u })
        {
            l.itemSize = itemSize;
            for (uint32_t indexOffset : { 0x0Cu, 0x08u, 0x10u, 0x14u })
            {
                l.indexOffset = indexOffset;
                Objects o(mem, l);
                int present = 0, match = 0;
                for (auto i : sample)
                {
                    Addr obj = o.At(i);
                    if (!obj)
                        continue;
                    present++;
                    match += mem.I32(obj + indexOffset, -1) == i;
                }
                if (present >= 32 && match * 100 >= present * 95)
                    return true;
            }
        }
    }
    return false;
}

} // namespace

bool FindObjectArray(const Mem& mem, const std::vector<Range>& data, ObjectArrayLayout& out)
{
    for (const auto& r : data)
    {
        for (Addr a = (r.begin + 7) & ~7ull; a + 0x30 <= r.end; a += 8)
        {
            for (const auto& order : kOrders)
            {
                int32_t num = mem.I32(a + order.num, -1);
                int32_t max = mem.I32(a + order.max, -1);
                if (num < 0x400 || num > max || max > Objects::MaxObjects)
                    continue;

                ObjectArrayLayout l;
                l.address = a;
                l.chunked = order.chunked;
                l.objectsOffset = order.objects;
                l.maxOffset = order.max;
                l.numOffset = order.num;
                l.maxChunksOffset = order.maxChunks;
                l.numChunksOffset = order.numChunks;

                Addr items = mem.Ptr(a + order.objects);
                if (!items)
                    continue;

                if (order.chunked)
                {
                    int32_t maxChunks = mem.I32(a + order.maxChunks, -1);
                    int32_t numChunks = mem.I32(a + order.numChunks, -1);
                    if (maxChunks <= 0 || numChunks <= 0 || numChunks > maxChunks || max % maxChunks != 0)
                        continue;
                    int32_t perChunk = max / maxChunks;
                    if (perChunk < 0x4000 || perChunk > 0x80000 || (perChunk & (perChunk - 1)) != 0)
                        continue;
                    if (numChunks != (num + perChunk - 1) / perChunk && numChunks != num / perChunk + 1)
                        continue;
                    bool chunksOk = true;
                    for (int32_t c = 0; c < numChunks && chunksOk; c++)
                        chunksOk = mem.Ptr(items + 8ull * c) != 0;
                    if (!chunksOk)
                        continue;
                    l.perChunk = uint32_t(perChunk);
                }

                if (!ValidateItems(mem, l))
                    continue;

                out = l;
                return true;
            }
        }
    }
    return false;
}

// ================================================================================================ reflection
std::string Reflection::NameOf(Addr object) const
{
    int32_t index = mem.I32(object + obj.nameOffset, -1);
    return index < 0 ? std::string() : names.Get(uint32_t(index));
}

std::string Reflection::FieldName(Addr field) const
{
    int32_t index = mem.I32(field + st.fieldNameOffset, -1);
    return index < 0 ? std::string() : names.Get(uint32_t(index));
}

bool Reflection::DiscoverUObjectLayout(std::string* log)
{
    const auto& ol = objects.Layout();
    const int32_t num = objects.Num();

    std::vector<Addr> sample;
    for (int32_t i = 1; i < num && sample.size() < 400; i += 1 + i / 64)
        if (Addr o = objects.At(i))
            sample.push_back(o);
    if (sample.size() < 50)
        return false;

    auto overlaps = [](uint32_t a, uint32_t an, uint32_t b, uint32_t bn) { return a < b + bn && b < a + an; };

    // Class: following ClassPrivate ends at "Class", whose class is itself
    Addr classClass = 0;
    for (uint32_t o = 0x08; o <= 0x30 && !classClass; o += 8)
    {
        if (overlaps(o, 8, ol.indexOffset, 4))
            continue;
        std::unordered_map<Addr, int> ends;
        for (Addr x : sample)
        {
            Addr c = x;
            for (int step = 0; step < 8 && c; step++)
            {
                Addr n = mem.Ptr(c + o);
                if (n == c)
                    break;
                c = n;
            }
            if (c && mem.Ptr(c + o) == c)
                ends[c]++;
        }
        for (auto& [end, count] : ends)
            if (count * 100 >= int(sample.size()) * 95)
            {
                obj.classOffset = o;
                classClass = end;
            }
    }
    if (!classClass)
        return false;

    // Name: the FName at which "Class" is called "Class" and nearly every object has a decodable name. With the
    // name pool the block bits (16 unless the game changed FNameBlockOffsetBits) are found at the same time: the
    // ones that decode the names of objects spread over the whole array best.
    std::vector<Addr> spread = sample;
    for (int32_t i = num - 1; i > 0 && spread.size() < 1000; i -= 1 + num / 600)
        if (Addr o = objects.At(i))
            spread.push_back(o);

    const bool pool = names.Layout().kind == NameLayout::Kind::Pool;
    const std::vector<uint32_t> bitChoices = pool ? std::vector<uint32_t> { 16, 15, 14, 17, 18, 13, 19, 20 }
                                                  : std::vector<uint32_t> { names.Layout().blockBits };
    bool nameFound = false;
    for (uint32_t o = 0x08; o <= 0x38 && !nameFound; o += 4)
    {
        if (overlaps(o, 4, obj.classOffset, 8) || overlaps(o, 4, ol.indexOffset, 4))
            continue;
        for (uint32_t bits : bitChoices)
        {
            names.SetBlockBits(bits);
            int32_t idx = mem.I32(classClass + o, -1);
            if (idx < 0 || !IEquals(names.Get(uint32_t(idx)), "Class"))
                continue;
            int good = 0;
            for (Addr x : spread)
            {
                int32_t i = mem.I32(x + o, -1);
                std::string s;
                good += i >= 0 && names.Get(uint32_t(i), s) && Printable(s);
            }
            if (good * 100 >= int(spread.size()) * 98)
            {
                obj.nameOffset = o;
                nameFound = true;
                break;
            }
        }
    }
    if (!nameFound)
        return false;

    // Outer: 0 or a live object, and the outer of "Class" is the package "/Script/CoreUObject"
    bool outerFound = false;
    for (uint32_t o = 0x08; o <= 0x40 && !outerFound; o += 8)
    {
        if (overlaps(o, 8, obj.classOffset, 8) || overlaps(o, 8, obj.nameOffset, 8) ||
            overlaps(o, 8, ol.indexOffset, 4))
            continue;
        Addr pkg = mem.Ptr(classClass + o);
        if (!pkg || !objects.IsLive(pkg) || !IEquals(NameOf(pkg), "/Script/CoreUObject"))
            continue;
        int good = 0, set = 0;
        for (Addr x : sample)
        {
            Addr v = 0;
            if (!mem.Get(x + o, v))
                continue;
            if (v == 0)
                good++;
            else if (objects.IsLive(v))
                good++, set++;
        }
        if (good * 100 >= int(sample.size()) * 95 && set * 100 >= int(sample.size()) * 30)
        {
            obj.outerOffset = o;
            outerFound = true;
        }
    }
    if (!outerFound)
        return false;

    Log(log, "UObject: InternalIndex +" + Hex(ol.indexOffset) + " ClassPrivate +" + Hex(obj.classOffset) +
                 " NamePrivate +" + Hex(obj.nameOffset) + " OuterPrivate +" + Hex(obj.outerOffset) +
                 " (FName block bits " + std::to_string(names.Layout().blockBits) + ")");
    return true;
}

Addr Reflection::FindType(const char* name, const char* typeClass, const char* package) const
{
    // One pass over the object array collects every class and script struct of a /Script/ package
    if (typeCache.empty())
    {
        std::unordered_map<Addr, std::string> classNames;
        const int32_t num = objects.Num();
        for (int32_t i = 0; i < num; i++)
        {
            Addr o = objects.At(i);
            if (!o)
                continue;
            Addr cls = ClassOf(o);
            if (!cls)
                continue;
            auto it = classNames.find(cls);
            if (it == classNames.end())
                it = classNames.emplace(cls, Lower(NameOf(cls))).first;
            if (it->second != "class" && it->second != "scriptstruct")
                continue;
            Addr outer = OuterOf(o);
            std::string pkg = outer ? Lower(NameOf(outer)) : std::string();
            if (pkg.rfind("/script/", 0) != 0)
                continue;
            std::string key = it->second + "|" + pkg + "|" + Lower(NameOf(o));
            typeCache.emplace(key, o); // first one wins
            typeCache.emplace(it->second + "||" + Lower(NameOf(o)), o);
        }
        typeCache.emplace("", 0);
    }

    std::string key = Lower(typeClass) + "|" + (package ? Lower(package) : std::string()) + "|" + Lower(name);
    auto it = typeCache.find(key);
    return it == typeCache.end() ? 0 : it->second;
}

bool Reflection::IsA(Addr object, Addr ustruct) const
{
    Addr c = ClassOf(object);
    for (int depth = 0; c && depth < 64; depth++, c = SuperOf(c))
        if (c == ustruct)
            return true;
    return false;
}

bool Reflection::DiscoverStructLayout(std::string* log)
{
    Addr structClass = FindType("Struct", "Class", "/Script/CoreUObject");
    Addr fieldClass = FindType("Field", "Class", "/Script/CoreUObject");
    Addr classClass = FindType("Class", "Class", "/Script/CoreUObject");
    Addr vec = FindType("Vector", "ScriptStruct", "/Script/CoreUObject");
    Addr guid = FindType("Guid", "ScriptStruct", "/Script/CoreUObject");
    Addr rot = FindType("Rotator", "ScriptStruct", "/Script/CoreUObject");
    if (!structClass || !fieldClass || !classClass || !vec || !guid || !rot)
    {
        Log(log, "core types not found");
        return false;
    }

    st.superOffset = 0;
    for (uint32_t o = 0x28; o <= 0x80 && !st.superOffset; o += 8)
        if (mem.Ptr(structClass + o) == fieldClass && mem.Ptr(classClass + o) == structClass)
            st.superOffset = o;
    if (!st.superOffset)
    {
        Log(log, "UStruct::SuperStruct not found");
        return false;
    }

    return FindStructLayoutFFieldOrUProperty(vec, guid, rot, log);
}

bool Reflection::FindStructLayoutFFieldOrUProperty(Addr vec, Addr guid, Addr rot, std::string* log)
{
    struct Known
    {
        Addr type;
        std::vector<const char*> fields;
    };
    const Known known[] = { { vec, { "X", "Y", "Z" } },
                            { rot, { "Pitch", "Yaw", "Roll" } },
                            { guid, { "A", "B", "C", "D" } } };

    for (uint32_t head = st.superOffset + 8; head <= st.superOffset + 0x40; head += 8)
    {
        Addr first[3];
        bool ok = true;
        for (int k = 0; k < 3 && ok; k++)
            ok = (first[k] = mem.Ptr(known[k].type + head)) != 0;
        if (!ok)
            continue;

        for (uint32_t nameOff = 0x08; nameOff <= 0x40; nameOff += 4)
        {
            st.fieldNameOffset = nameOff;
            bool names_ok = true;
            for (int k = 0; k < 3 && names_ok; k++)
                names_ok = IEquals(FieldName(first[k]), known[k].fields[0]);
            if (!names_ok)
                continue;

            for (uint32_t nextOff = 0x08; nextOff <= 0x58; nextOff += 8)
            {
                if (nextOff < nameOff + 8 && nameOff < nextOff + 8)
                    continue;

                // every known struct has exactly its known fields in the chain
                std::vector<std::vector<Addr>> chains;
                bool chain_ok = true;
                for (int k = 0; k < 3 && chain_ok; k++)
                {
                    std::vector<Addr> c;
                    Addr f = first[k];
                    for (size_t i = 0; i < known[k].fields.size() && chain_ok; i++)
                    {
                        chain_ok = f && IEquals(FieldName(f), known[k].fields[i]);
                        c.push_back(f);
                        f = chain_ok ? mem.Ptr(f + nextOff) : 0;
                    }
                    Addr after = 1;
                    chain_ok = chain_ok && mem.Get(c.back() + nextOff, after) && after == 0;
                    chains.push_back(c);
                }
                if (!chain_ok)
                    continue;

                // Offset_Internal: Guid A..D at 0,4,8,12, vector and rotator components at 0,s,2s
                for (uint32_t s : { 4u, 8u })
                {
                    int offsetInternal = -1, elementSize = -1;
                    for (uint32_t o = 0x20; o <= 0x90 && (offsetInternal < 0 || elementSize < 0); o += 4)
                    {
                        bool isOffset = true, isSize = true;
                        for (int k = 0; k < 3; k++)
                        {
                            uint32_t step = k == 2 ? 4 : s;
                            for (size_t i = 0; i < chains[k].size(); i++)
                            {
                                int32_t v = mem.I32(chains[k][i] + o, -1);
                                isOffset = isOffset && v == int32_t(step * i);
                                isSize = isSize && v == int32_t(step);
                            }
                        }
                        if (isOffset && offsetInternal < 0)
                            offsetInternal = int(o);
                        if (isSize && elementSize < 0)
                            elementSize = int(o);
                    }
                    if (offsetInternal < 0 || elementSize < 0)
                        continue;

                    st.childrenOffset = head;
                    st.fieldNextOffset = nextOff;
                    st.offsetInternalOffset = uint32_t(offsetInternal);
                    st.elementSizeOffset = uint32_t(elementSize);
                    st.realSize = s;
                    st.fieldsAreUObjects = objects.IsLive(first[0]);

                    Log(log,
                        std::string(st.fieldsAreUObjects ? "UProperty (UField chain)" : "FProperty (FField chain)") +
                            ": SuperStruct +" + Hex(st.superOffset) + " head +" + Hex(head) + " field name +" +
                            Hex(nameOff) + " next +" + Hex(nextOff) + " Offset_Internal +" + Hex(offsetInternal) +
                            " ElementSize +" + Hex(elementSize) + " real " + std::to_string(s) + " bytes");
                    return true;
                }
            }
        }
    }

    Log(log, "property chain layout not found");
    return false;
}

FieldInfo Reflection::FindField(Addr ustruct, const char* name) const
{
    std::unordered_set<Addr> seen;
    Addr s = ustruct;
    for (int depth = 0; s && depth < 64; depth++, s = SuperOf(s))
    {
        Addr f = mem.Ptr(s + st.childrenOffset);
        for (int n = 0; f && n < 20000 && seen.insert(f).second; n++, f = mem.Ptr(f + st.fieldNextOffset))
        {
            if (IEquals(FieldName(f), name))
            {
                FieldInfo info;
                info.offset = mem.I32(f + st.offsetInternalOffset, -1);
                info.elementSize = mem.I32(f + st.elementSizeOffset, 0);
                return info;
            }
        }
    }
    return {};
}

// ================================================================================================ camera
bool ResolveCameraOffsets(Reflection& r, CameraOffsets& o, std::string* log)
{
    const Addr pcm = r.FindType("PlayerCameraManager", "Class", "/Script/Engine");
    const Addr cce = r.FindType("CameraCacheEntry", "ScriptStruct", "/Script/Engine");
    const Addr mvi = r.FindType("MinimalViewInfo", "ScriptStruct", "/Script/Engine");
    const Addr vec = r.FindType("Vector", "ScriptStruct", "/Script/CoreUObject");
    const Addr rot = r.FindType("Rotator", "ScriptStruct", "/Script/CoreUObject");
    const Addr engine = r.FindType("Engine", "Class", "/Script/Engine");
    const Addr gvc = r.FindType("GameViewportClient", "Class", "/Script/Engine");
    const Addr world = r.FindType("World", "Class", "/Script/Engine");
    const Addr gi = r.FindType("GameInstance", "Class", "/Script/Engine");
    const Addr player = r.FindType("Player", "Class", "/Script/Engine");
    const Addr pc = r.FindType("PlayerController", "Class", "/Script/Engine");

    if (!pcm || !cce || !mvi || !vec || !rot)
    {
        Log(log, "camera types not found");
        return false;
    }

    auto field = [&](Addr s, std::initializer_list<const char*> names, int32_t expectSize = 0)
    {
        for (auto n : names)
        {
            auto f = r.FindField(s, n);
            if (f.offset >= 0 && (expectSize == 0 || f.elementSize == expectSize))
                return f.offset;
        }
        return -1;
    };

    o.realSize = r.st.realSize;
    const int32_t vsize = int32_t(3 * o.realSize);
    o.cameraCache = field(pcm, { "CameraCachePrivate", "CameraCache" });
    o.timeStamp = field(cce, { "TimeStamp" }, 4);
    o.pov = field(cce, { "POV" });
    o.location = field(mvi, { "Location" }, vsize);
    o.rotation = field(mvi, { "Rotation" }, vsize);
    o.fov = field(mvi, { "FOV" }, 4);
    const char* vn[3] = { "X", "Y", "Z" };
    const char* rn[3] = { "Pitch", "Yaw", "Roll" };
    for (int i = 0; i < 3; i++)
    {
        o.vec[i] = field(vec, { vn[i] }, int32_t(o.realSize));
        o.rot[i] = field(rot, { rn[i] }, int32_t(o.realSize));
    }
    o.cameraManagerClass = pcm;

    if (engine && gvc && world && gi && player && pc)
    {
        o.engineGameViewport = field(engine, { "GameViewport" }, 8);
        o.viewportWorld = field(gvc, { "World" }, 8);
        o.worldGameInstance = field(world, { "OwningGameInstance" }, 8);
        o.gameInstanceLocalPlayers = field(gi, { "LocalPlayers" });
        o.playerController = field(player, { "PlayerController" }, 8);
        o.controllerCameraManager = field(pc, { "PlayerCameraManager" }, 8);
        o.engineClass = engine;
    }

    bool ok = o.cameraCache >= 0 && o.timeStamp >= 0 && o.pov >= 0 && o.location >= 0 && o.rotation >= 0 &&
              o.fov >= 0 && o.vec[2] >= 0 && o.rot[2] >= 0;

    Log(log, "camera: CameraCachePrivate +" + Hex(uint64_t(o.cameraCache)) + " TimeStamp +" +
                 Hex(uint64_t(o.timeStamp)) + " POV +" + Hex(uint64_t(o.pov)) + " Location +" +
                 Hex(uint64_t(o.location)) + " Rotation +" + Hex(uint64_t(o.rotation)) + " FOV +" +
                 Hex(uint64_t(o.fov)) + (ok ? "" : " (incomplete)"));
    Log(log, "chain: Engine.GameViewport +" + Hex(uint64_t(o.engineGameViewport)) + " GameViewportClient.World +" +
                 Hex(uint64_t(o.viewportWorld)) + " World.OwningGameInstance +" + Hex(uint64_t(o.worldGameInstance)) +
                 " GameInstance.LocalPlayers +" + Hex(uint64_t(o.gameInstanceLocalPlayers)) +
                 " Player.PlayerController +" + Hex(uint64_t(o.playerController)) +
                 " PlayerController.PlayerCameraManager +" + Hex(uint64_t(o.controllerCameraManager)));
    return ok;
}

Addr FindEngine(Reflection& r, const CameraOffsets& o)
{
    if (!o.engineClass)
        return 0;

    // Most objects share a few classes, each class is checked against UEngine once
    std::unordered_map<Addr, bool> engineClasses;
    const int32_t num = r.objects.Num();
    for (int32_t i = 0; i < num; i++)
    {
        Addr x = r.objects.At(i);
        Addr cls = x ? r.ClassOf(x) : 0;
        if (!cls)
            continue;
        auto it = engineClasses.find(cls);
        if (it == engineClasses.end())
            it = engineClasses.emplace(cls, r.IsA(x, o.engineClass)).first;
        if (it->second && r.NameOf(x).rfind("Default__", 0) != 0)
            return x;
    }
    return 0;
}

Addr FindLocalCameraManager(Reflection& r, const CameraOffsets& o, Addr engine, int32_t* localPlayers)
{
    if (localPlayers)
        *localPlayers = 0;

    if (!engine || o.engineGameViewport < 0 || o.viewportWorld < 0 || o.worldGameInstance < 0 ||
        o.gameInstanceLocalPlayers < 0 || o.playerController < 0 || o.controllerCameraManager < 0)
        return 0;

    auto live = [&](Addr p) { return p && r.objects.IsLive(p) ? p : 0; };

    Addr viewport = live(r.mem.Ptr(engine + o.engineGameViewport));
    Addr world = viewport ? live(r.mem.Ptr(viewport + o.viewportWorld)) : 0;
    Addr gi = world ? live(r.mem.Ptr(world + o.worldGameInstance)) : 0;
    if (!gi)
        return 0;

    // TArray<ULocalPlayer*>: { Data, Num, Max }
    Addr data = r.mem.Ptr(gi + o.gameInstanceLocalPlayers);
    int32_t num = r.mem.I32(gi + o.gameInstanceLocalPlayers + 8, 0);
    if (!data || num < 1 || num > 8)
        return 0;
    if (localPlayers)
        *localPlayers = num;

    Addr player = live(r.mem.Ptr(data));
    Addr pc = player ? live(r.mem.Ptr(player + o.playerController)) : 0;
    Addr pcm = pc ? live(r.mem.Ptr(pc + o.controllerCameraManager)) : 0;
    return pcm && r.IsA(pcm, o.cameraManagerClass) ? pcm : 0;
}

bool ReadCamera(const Mem& mem, Addr pcm, const CameraOffsets& o, CameraSample& out)
{
    if (!pcm || o.cameraCache < 0)
        return false;

    const uint32_t rs = o.realSize;
    const int32_t end = std::max({ o.timeStamp + 4, o.pov + o.location + int32_t(3 * rs),
                                   o.pov + o.rotation + int32_t(3 * rs), o.pov + o.fov + 4 });
    if (end <= 0 || end > 0x400)
        return false;

    const Addr base = pcm + uint32_t(o.cameraCache);
    uint8_t a[0x400], b[0x400];

    // The game thread may be writing the cache while it is copied: accept only two identical copies
    for (int attempt = 0; attempt < 4; attempt++)
    {
        if (!mem.Read(base, a, size_t(end)) || !mem.Read(base, b, size_t(end)))
            return false;
        if (std::memcmp(a, b, size_t(end)) != 0)
            continue;

        auto real = [&](int32_t off)
        {
            if (rs == 8)
            {
                double d;
                std::memcpy(&d, a + off, 8);
                return d;
            }
            float f;
            std::memcpy(&f, a + off, 4);
            return double(f);
        };

        for (int i = 0; i < 3; i++)
        {
            out.location[i] = real(o.pov + o.location + o.vec[i]);
            out.rotation[i] = real(o.pov + o.rotation + o.rot[i]);
        }
        std::memcpy(&out.fov, a + o.pov + o.fov, 4);
        std::memcpy(&out.timeStamp, a + o.timeStamp, 4);

        for (int i = 0; i < 3; i++)
            if (!std::isfinite(out.location[i]) || !std::isfinite(out.rotation[i]) || std::fabs(out.rotation[i]) > 1e6)
                return false;
        return std::isfinite(out.timeStamp) && out.fov > 1.0f && out.fov < 179.0f;
    }
    return false;
}

void CameraBasis(const double rotation[3], float forward[3], float right[3], float up[3])
{
    const double d2r = 3.14159265358979323846 / 180.0;
    double sp = std::sin(rotation[0] * d2r), cp = std::cos(rotation[0] * d2r);
    double sy = std::sin(rotation[1] * d2r), cy = std::cos(rotation[1] * d2r);
    double sr = std::sin(rotation[2] * d2r), cr = std::cos(rotation[2] * d2r);

    forward[0] = float(cp * cy);
    forward[1] = float(cp * sy);
    forward[2] = float(sp);

    right[0] = float(sr * sp * cy - cr * sy);
    right[1] = float(sr * sp * sy + cr * cy);
    right[2] = float(-sr * cp);

    up[0] = float(-(cr * sp * cy + sr * sy));
    up[1] = float(cy * sr - cr * sp * sy);
    up[2] = float(cr * cp);
}

// ================================================================================================ resolver
bool Resolver::Run(const std::vector<Range>& data, std::string* log)
{
    return FindObjects(data, log) && FindLayout(data, log) && ResolveOffsets(log);
}

bool Resolver::FindObjects(const std::vector<Range>& data, std::string* log)
{
    reflection.reset();
    names.reset();
    objects.reset();

    ObjectArrayLayout ol;
    if (!FindObjectArray(mem, data, ol))
    {
        Log(log, "object array not found");
        return false;
    }
    objects = std::make_unique<Objects>(mem, ol);
    Log(log, "object array (ObjObjects) at " + Hex(ol.address) + ", " + std::to_string(objects->Num()) +
                 " objects, item size " + Hex(ol.itemSize) + ", object +" + Hex(ol.objectOffset) +
                 (ol.chunked ? ", chunked" : ", fixed"));
    return true;
}

bool Resolver::FindLayout(const std::vector<Range>& data, std::string* log)
{
    if (!objects)
        return false;

    auto candidates = FindNamePools(mem, data);
    auto arrays = FindNameArrays(mem, data);
    candidates.insert(candidates.end(), arrays.begin(), arrays.end());

    for (const auto& nl : candidates)
    {
        names = std::make_unique<Names>(mem, nl);
        reflection = std::make_unique<Reflection>(mem, *names, *objects);
        std::string l;
        if (!reflection->DiscoverUObjectLayout(&l))
        {
            Log(log, std::string("names at ") + Hex(nl.address) + " rejected: object names do not decode");
            continue;
        }
        Log(log, std::string(nl.kind == NameLayout::Kind::Pool ? "FNamePool" : "TNameEntryArray") + " at " +
                     Hex(nl.address) +
                     (nl.kind == NameLayout::Kind::Pool
                          ? ", stride " + std::to_string(nl.stride) + ", header +" + Hex(nl.headerOffset) +
                                ", len >> " + std::to_string(nl.lenShift)
                          : ", name +" + Hex(nl.entryNameOffset)));
        Log(log, l.substr(0, l.size() - 1));
        if (!reflection->DiscoverStructLayout(log))
        {
            reflection.reset();
            return false;
        }
        return true;
    }

    Log(log, "no usable name storage");
    reflection.reset();
    names.reset();
    return false;
}

bool Resolver::ResolveOffsets(std::string* log) { return reflection && ResolveCameraOffsets(*reflection, camera, log); }

} // namespace uecam
