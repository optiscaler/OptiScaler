#ifdef VK_MODE
struct RegionConvertParams
{
    int2 sourceOffset;
    int2 sourceSize;
    int2 targetOffset;
    int2 targetSize;
    float4 scale;
    float4 bias;
    int2 fieldOffset;
    int2 fieldSize;
    float2 fieldScale;
    float2 fieldBias;
    uint encodeSrgb;
    uint mode;
};

[[vk::push_constant]] RegionConvertParams Params;
#define sourceOffset Params.sourceOffset
#define sourceSize Params.sourceSize
#define targetOffset Params.targetOffset
#define targetSize Params.targetSize
#define scale Params.scale
#define bias Params.bias
#define fieldOffset Params.fieldOffset
#define fieldSize Params.fieldSize
#define fieldScale Params.fieldScale
#define fieldBias Params.fieldBias
#define encodeSrgb Params.encodeSrgb
#define mode Params.mode
#else
cbuffer Params : register(b0)
{
    int2 sourceOffset;
    int2 sourceSize;
    int2 targetOffset;
    int2 targetSize;
    float4 scale;
    float4 bias;
    int2 fieldOffset;
    int2 fieldSize;
    float2 fieldScale;
    float2 fieldBias;
    uint encodeSrgb;
    uint mode;
};
#endif

#ifdef VK_MODE
[[vk::binding(0, 0)]]
#endif
Texture2D<float4> SourceTexture : register(t0);

#ifdef VK_MODE
[[vk::binding(1, 0)]]
#endif
Texture2D<float4> FieldTexture : register(t1);

#ifdef VK_MODE
[[vk::binding(2, 0)]]
#endif
RWTexture2D<float4> DestinationTexture : register(u0);

// Bilinear, the field is often of a lower resolution
float2 DistortionField(float2 uv)
{
    float2 position = clamp(uv * float2(fieldSize) - 0.5, 0.0, float2(fieldSize - 1));
    int2 first = int2(position);
    int2 second = min(first + 1, fieldSize - 1);
    float2 weight = position - float2(first);

    float2 a = FieldTexture.Load(int3(fieldOffset + first, 0)).rg;
    float2 b = FieldTexture.Load(int3(fieldOffset + int2(second.x, first.y), 0)).rg;
    float2 c = FieldTexture.Load(int3(fieldOffset + int2(first.x, second.y), 0)).rg;
    float2 d = FieldTexture.Load(int3(fieldOffset + second, 0)).rg;

    return lerp(lerp(a, b, weight.x), lerp(c, d, weight.x), weight.y) * fieldScale + fieldBias;
}

float3 LinearToSrgb(float3 color)
{
    float3 low = color * 12.92;
    float3 high = 1.055 * pow(color, 1.0 / 2.4) - 0.055;
    return lerp(high, low, step(color, 0.0031308));
}

// mode: 0 copy, 1 moved to where the distortion puts it, 2 the same for motion vectors, which get distorted too
[numthreads(16, 16, 1)]
void CSMain(uint3 dispatchThreadID : SV_DispatchThreadID)
{
    int2 position = int2(dispatchThreadID.xy) - targetOffset;

    if (any(position < 0) || any(position >= targetSize))
    {
        DestinationTexture[dispatchThreadID.xy] = 0.0;
        return;
    }

    float2 uv = (float2(position) + 0.5) / float2(targetSize);
    float2 undistorted = uv;

    if (mode != 0)
        undistorted += DistortionField(uv);

    int2 source = clamp(int2(floor(undistorted * float2(sourceSize))), 0, sourceSize - 1);
    float4 value = SourceTexture.Load(int3(sourceOffset + source, 0)) * scale + bias;

    if (mode == 2)
    {
        // The distorted position that shows the previous undistorted one, the field only leads the other way
        float2 previous = undistorted + value.xy;
        float2 distorted = uv + value.xy;

        for (int i = 0; i < 4; i++)
            distorted = previous - DistortionField(distorted);

        value = float4((distorted - uv) * float2(targetSize), 0.0, 0.0);
    }

    if (encodeSrgb != 0)
        value.rgb = LinearToSrgb(saturate(value.rgb));

    DestinationTexture[dispatchThreadID.xy] = value;
}
