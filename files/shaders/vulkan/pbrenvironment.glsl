// Shared with the unit tests (apps/components_tests/render/environment.cpp).
float pbrDefaultDielectricWeight(float roughness, float metalness, bool hasPropertiesMap)
{
    return roughness >= 0.0f || metalness > 0.0f || hasPropertiesMap ? 1.0f : 0.0f;
}
