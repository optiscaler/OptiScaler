// Dependency free core of an in-process Unreal Engine game thread camera reader.
//
// Everything goes through Mem::read, which must never fault: in OptiScaler it is a VirtualQuery checked, SEH guarded
// memcpy; in the tests it reads a synthetic memory image. No engine code is ever called and nothing is written.
//
// Pipeline:
//   FindNamePool / FindNameArray  structural scan of the module's writable sections ("None", "ByteProperty", header)
//   FindObjectArray               structural scan, validated by InternalIndex == slot for sampled objects
//   DiscoverUObjectLayout         Class (self cycle), Name (decodes "Class"), Outer
//   DiscoverStructLayout          SuperStruct, property chain head, field name/next, Offset_Internal, ElementSize,
//                                 all found from FVector/FGuid/FRotator whose layouts are known
//   ResolveCameraOffsets          PlayerCameraManager.CameraCachePrivate -> FCameraCacheEntry.POV/TimeStamp ->
//                                 FMinimalViewInfo.Location/Rotation/FOV plus the GEngine -> PlayerCameraManager chain
//   FindLocalCameraManager        GameEngine instance -> GameViewport -> World -> OwningGameInstance -> LocalPlayers[0]
//                                 -> PlayerController -> PlayerCameraManager, every pointer validated against the
//                                 object array
//   ReadCamera                    copy of the camera cache, read twice until two copies agree
//
// Every value read from the game is untrusted: counts and sizes are bounds checked, every loop is capped, and objects
// that are freed or reallocated in the middle of a walk only make a lookup fail.
#pragma once

#include <cstddef>
#include <cstdint>
#include <memory>
#include <string>
#include <unordered_map>
#include <vector>

namespace uecam
{

using Addr = uint64_t;

// Returns false when any byte of [addr, addr + size) cannot be read. Must not fault.
using ReadFn = bool (*)(void* context, Addr addr, void* out, size_t size);

struct Range
{
    Addr begin;
    Addr end;
};

class Mem
{
    ReadFn readFn;
    void* context;

  public:
    Mem(ReadFn fn, void* ctx) : readFn(fn), context(ctx) {}

    static bool Plausible(Addr v) { return v >= 0x10000 && v < 0x00007FFFFFFF0000ull; }

    bool Read(Addr a, void* out, size_t n) const { return Plausible(a) && readFn(context, a, out, n); }

    template <class T> bool Get(Addr a, T& v) const { return Read(a, &v, sizeof(T)); }

    // A pointer that is 8 byte aligned and plausible, 0 otherwise
    Addr Ptr(Addr a) const
    {
        Addr v = 0;
        if (!Get(a, v) || !Plausible(v) || (v & 7) != 0)
            return 0;
        return v;
    }

    int32_t I32(Addr a, int32_t fallback = INT32_MIN) const
    {
        int32_t v = 0;
        return Get(a, v) ? v : fallback;
    }
};

// ------------------------------------------------------------------------------------------------ names
struct NameLayout
{
    enum class Kind
    {
        None,
        Pool,  // FNamePool, UE 4.23+
        Array, // TNameEntryArray (GNames), before 4.23
    } kind = Kind::None;

    Addr address = 0; // the FNamePool, or the TNameEntryArray itself

    // Pool
    uint32_t blocksOffset = 0x10;
    uint32_t currentBlockOffset = 0x8;
    uint32_t blockBits = 16;
    uint32_t stride = 2;
    uint32_t headerOffset = 0; // 4 when a ComparisonId precedes the header (case preserving builds)
    uint32_t lenShift = 6;

    // Array
    uint32_t entryNameOffset = 0x10;
    uint32_t entryIndexOffset = 0;
    uint32_t chunkSize = 16384;
};

class Names
{
    const Mem& mem;
    NameLayout layout;
    mutable std::unordered_map<uint32_t, std::string> cache;

  public:
    Names(const Mem& m, NameLayout l) : mem(m), layout(l) {}
    const NameLayout& Layout() const { return layout; }
    void SetBlockBits(uint32_t bits)
    {
        layout.blockBits = bits;
        cache.clear();
    }

    // Plain string of a name index (without the _N number suffix), false when it does not decode
    bool Get(uint32_t index, std::string& out) const;
    std::string Get(uint32_t index) const
    {
        std::string s;
        return Get(index, s) ? s : std::string();
    }
};

// Every structurally plausible name storage, most likely first. A copy of the first names elsewhere in memory also
// looks like this, the object names decide (see Resolver).
std::vector<NameLayout> FindNamePools(const Mem& mem, const std::vector<Range>& data);
std::vector<NameLayout> FindNameArrays(const Mem& mem, const std::vector<Range>& data);

// ------------------------------------------------------------------------------------------------ objects
struct ObjectArrayLayout
{
    Addr address = 0; // FUObjectArray::ObjObjects
    bool chunked = true;
    uint32_t objectsOffset = 0x00;
    uint32_t maxOffset = 0x10;
    uint32_t numOffset = 0x14;
    uint32_t maxChunksOffset = 0x18;
    uint32_t numChunksOffset = 0x1C;
    uint32_t perChunk = 65536;
    uint32_t itemSize = 0x18;
    uint32_t objectOffset = 0x00; // FUObjectItem::Object
    uint32_t indexOffset = 0x0C;  // UObjectBase::InternalIndex, found together with the array
};

class Objects
{
    const Mem& mem;
    ObjectArrayLayout layout;

  public:
    // FindObjectArray accepts no more than this, a larger count read later is a torn or freed array
    static constexpr int32_t MaxObjects = 0x4000000;

    Objects(const Mem& m, ObjectArrayLayout l) : mem(m), layout(l) {}
    const ObjectArrayLayout& Layout() const { return layout; }
    int32_t Num() const;
    Addr At(int32_t index) const;
    // The object is in the array at its own InternalIndex, i.e. it is alive
    bool IsLive(Addr object) const;
};

bool FindObjectArray(const Mem& mem, const std::vector<Range>& data, ObjectArrayLayout& out);

// ------------------------------------------------------------------------------------------------ reflection
struct UObjectLayout
{
    uint32_t classOffset = 0x10;
    uint32_t nameOffset = 0x18;
    uint32_t outerOffset = 0x20;
};

struct StructLayout
{
    uint32_t superOffset = 0;
    uint32_t childrenOffset = 0; // UStruct::ChildProperties (FField) or UStruct::Children (UProperty, before 4.25)
    bool fieldsAreUObjects = false;
    uint32_t fieldNameOffset = 0;
    uint32_t fieldNextOffset = 0;
    uint32_t offsetInternalOffset = 0;
    uint32_t elementSizeOffset = 0;
    uint32_t realSize = 0; // 4 = float vectors (UE4), 8 = double vectors (UE5 large world coordinates)
};

struct FieldInfo
{
    int32_t offset = -1;
    int32_t elementSize = 0;
};

class Reflection
{
  public:
    const Mem& mem;
    Names& names;
    Objects& objects;
    UObjectLayout obj;
    StructLayout st;

    Reflection(const Mem& m, Names& n, Objects& o) : mem(m), names(n), objects(o) {}

    bool DiscoverUObjectLayout(std::string* log = nullptr);
    bool DiscoverStructLayout(std::string* log = nullptr);

    std::string NameOf(Addr object) const;
    Addr ClassOf(Addr object) const { return mem.Ptr(object + obj.classOffset); }
    Addr OuterOf(Addr object) const { return mem.Ptr(object + obj.outerOffset); }
    Addr SuperOf(Addr ustruct) const { return mem.Ptr(ustruct + st.superOffset); }

    // A class or script struct by name; package like "/Script/Engine" or nullptr for any
    Addr FindType(const char* name, const char* typeClass, const char* package) const;
    bool IsA(Addr object, Addr ustruct) const;
    // Searches the struct and its supers, case insensitive like FName
    FieldInfo FindField(Addr ustruct, const char* name) const;

  private:
    std::string FieldName(Addr field) const;
    bool FindStructLayoutFFieldOrUProperty(Addr vec, Addr guid, Addr rot, std::string* log);
    mutable std::unordered_map<std::string, Addr> typeCache;
};

// ------------------------------------------------------------------------------------------------ camera
struct CameraOffsets
{
    int32_t cameraCache = -1; // APlayerCameraManager::CameraCachePrivate
    int32_t timeStamp = -1;   // FCameraCacheEntry::TimeStamp
    int32_t pov = -1;         // FCameraCacheEntry::POV
    int32_t location = -1;    // FMinimalViewInfo
    int32_t rotation = -1;
    int32_t fov = -1;
    int32_t vec[3] = { -1, -1, -1 }; // FVector X Y Z
    int32_t rot[3] = { -1, -1, -1 }; // FRotator Pitch Yaw Roll
    uint32_t realSize = 4;

    // GEngine -> ... -> PlayerCameraManager
    int32_t engineGameViewport = -1;
    int32_t viewportWorld = -1;
    int32_t worldGameInstance = -1;
    int32_t gameInstanceLocalPlayers = -1;
    int32_t playerController = -1;
    int32_t controllerCameraManager = -1;

    Addr cameraManagerClass = 0;
    Addr engineClass = 0;
};

struct CameraSample
{
    double location[3];
    double rotation[3]; // pitch yaw roll, degrees
    float fov;          // horizontal, degrees
    float timeStamp;    // world time of the camera update
};

bool ResolveCameraOffsets(Reflection& r, CameraOffsets& out, std::string* log = nullptr);
Addr FindEngine(Reflection& r, const CameraOffsets& o);
// localPlayers, when given, gets GameInstance.LocalPlayers.Num (0 when the chain breaks before it)
Addr FindLocalCameraManager(Reflection& r, const CameraOffsets& o, Addr engine, int32_t* localPlayers = nullptr);
bool ReadCamera(const Mem& mem, Addr cameraManager, const CameraOffsets& o, CameraSample& out);

// Basis like OptiScaler's InputUeLowLatency::GetCameraBasis
void CameraBasis(const double rotation[3], float forward[3], float right[3], float up[3]);

// The one time resolution: globals, layouts, camera offsets. Run does all steps, the steps can also be run one by one
// (FindObjects, then FindLayout, then ResolveOffsets) to retry or report each of them separately.
class Resolver
{
  public:
    explicit Resolver(const Mem& m) : mem(m) {}
    bool Run(const std::vector<Range>& data, std::string* log = nullptr);

    bool FindObjects(const std::vector<Range>& data, std::string* log = nullptr);
    // Name storage, UObject and UStruct layouts, needs FindObjects
    bool FindLayout(const std::vector<Range>& data, std::string* log = nullptr);
    // Camera and player chain offsets, needs FindLayout
    bool ResolveOffsets(std::string* log = nullptr);

    const Mem& mem;
    std::unique_ptr<Names> names;
    std::unique_ptr<Objects> objects;
    std::unique_ptr<Reflection> reflection;
    CameraOffsets camera;
};

} // namespace uecam
