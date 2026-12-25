struct InstanceData
{
    mat4 clipFromModel;
    vec4 tint;
    vec4 parameters;
    vec4 uvRow0;
    vec4 uvRow1;
    vec4 maskRow0;
    vec4 maskRow1;
    mat4 viewFromModel;
    mat4 normalFromModel;
    vec4 diffuse;
    vec4 ambient;
    vec4 emission;
    vec4 specular;
    vec4 sunPosition;
    vec4 sunAmbient;
    vec4 sunDiffuse;
    vec4 sunSpecular;
    uvec4 lighting;
    vec4 clipPlane;
    // Bindless texture-array slots (zero selects the white fallback): x diffuse,
    // y mask/reflection; pbrSlots: normal, specular, properties, emissive;
    // legacySlots: dark, detail, decal, emissive.
    uvec4 textureSlots;
    uvec4 pbrSlots;
    vec4 uv2Row0;
    vec4 uv2Row1;
    uvec4 legacySlots;
    // x: legacy map nibbles (channel | 4 = present), y: PBR map UV channels
    // (two bits per map), z: legacy map gamma flags, 16: in first person.
    uvec4 mapData;
    // x: particle size, y: soft falloff depth, z: water height relative to the
    // height fog base, w: bit-cast soft particle flags.
    vec4 softParams;
};
struct PointLight
{
    vec4 position;
    vec4 ambient;
    vec4 diffuse;
    vec4 specular;
    vec4 attenuation;
};
layout(std430, set = 2, binding = 0) readonly buffer InstanceBuffer
{
    InstanceData instances[];
};
layout(std430, set = 2, binding = 1) readonly buffer LightBuffer
{
    PointLight lights[];
};
#include "clusteredlights.glsl"
