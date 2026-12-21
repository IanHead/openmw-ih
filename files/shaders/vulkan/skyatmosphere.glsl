#ifndef SKY_ATMOSPHERE_GLSL
#define SKY_ATMOSPHERE_GLSL
// Atmosphere model of the physical sky, shared by skytransmittance.comp and
// skyview.comp. Ported from VAIO (Rafael's Shader Pack, GPLv3), whose sky
// follows the work below.
/*
 * Copyright (c) 2023 Fernando García Liñán
 *
 * Permission is hereby granted, free of charge, to any person obtaining a
 * copy of this software and associated documentation files (the "Software"),
 * to deal in the Software without restriction, including without limitation
 * the rights to use, copy, modify, merge, publish, distribute, sublicense,
 * and/or sell copies of the Software, and to permit persons to whom the
 * Software is furnished to do so, subject to the following conditions:
 *
 * The above copyright notice and this permission notice shall be included in
 * all copies or substantial portions of the Software.
 *
 * THE SOFTWARE IS PROVIDED "AS IS", WITHOUT WARRANTY OF ANY KIND, EXPRESS
 * OR IMPLIED, INCLUDING BUT NOT LIMITED TO THE WARRANTIES OF MERCHANTABILITY,
 * FITNESS FOR A PARTICULAR PURPOSE AND NONINFRINGEMENT. IN NO EVENT SHALL THE
 * AUTHORS OR COPYRIGHT HOLDERS BE LIABLE FOR ANY CLAIM, DAMAGES OR OTHER
 * LIABILITY, WHETHER IN AN ACTION OF CONTRACT, TORT OR OTHERWISE, ARISING
 * FROM, OUT OF OR IN CONNECTION WITH THE SOFTWARE OR THE USE OR OTHER
 * DEALINGS IN THE SOFTWARE.
 */

// Matches the push constants of VulkanBackend::recordPhysicalSky.
layout(push_constant) uniform SkyAtmosphere
{
    // Sun spectral irradiance at four wavelengths.
    vec4 irradiance;
    // x: aerosol base density, y: aerosol height scale (km).
    vec4 aerosol;
    // xyz: sun direction to scatter for; w: eye altitude (km).
    vec4 sun;
}
atmosphere;

const float PI = 3.14159265358979323846;
const float INV_PI = 0.31830988618379067154;
const int TRANSMITTANCE_STEPS = 32;
const int IN_SCATTERING_STEPS = 32;
const float EARTH_RADIUS = 6371.0; // km
const float ATMOSPHERE_THICKNESS = 100.0; // km
const float ATMOSPHERE_RADIUS = EARTH_RADIUS + ATMOSPHERE_THICKNESS;
const float AEROSOL_TURBIDITY = 1.0;
const vec4 GROUND_ALBEDO = vec4(0.3);
const vec4 MolecularScatteringCoefficientBase = vec4(6.605e-3, 1.067e-2, 1.842e-2, 3.156e-2);
const vec4 OzoneAbsorptionCrossSection = vec4(3.472e-21, 3.914e-21, 1.349e-21, 11.03e-23) * 1e-4;
const vec4 AerosolAbsorptionCrossSection = vec4(2.8722e-24, 4.6168e-24, 7.9706e-24, 1.3578e-23);
const vec4 AerosolScatteringCrossSection = vec4(1.5908e-22, 1.7711e-22, 2.0942e-22, 2.4033e-22);

float aerosolDensity(float h)
{
    return atmosphere.aerosol.x * (exp(-h / atmosphere.aerosol.y) + (2e6 / atmosphere.aerosol.x));
}

vec4 molecularAbsorptionCoefficient(float h)
{
    h += 1e-4; // Avoid division by 0
    float t = log(h) - 3.22261;
    float density = 3.78547397e20 * (1.0 / h) * exp(-t * t * 5.55555555);
    return OzoneAbsorptionCrossSection * 325.0 * density;
}

vec4 molecularScatteringCoefficient(float h)
{
    return MolecularScatteringCoefficientBase * exp(-0.07771971 * pow(h, 1.16364243));
}

void atmosphereCollisionCoefficients(in float h, out vec4 aerosolAbsorption, out vec4 aerosolScattering,
    out vec4 molecularAbsorption, out vec4 molecularScattering, out vec4 extinction)
{
    h = max(h, 0.0); // In case height is negative
    float density = aerosolDensity(h);
    aerosolAbsorption = AerosolAbsorptionCrossSection * density * AEROSOL_TURBIDITY;
    aerosolScattering = AerosolScatteringCrossSection * density * AEROSOL_TURBIDITY;
    molecularAbsorption = molecularAbsorptionCoefficient(h);
    molecularScattering = molecularScatteringCoefficient(h);
    extinction = aerosolAbsorption + aerosolScattering + molecularAbsorption + molecularScattering;
}

float raySphereIntersection(vec3 ro, vec3 rd, float radius)
{
    float b = dot(ro, rd);
    float c = dot(ro, ro) - radius * radius;
    if (c > 0.0 && b > 0.0)
        return -1.0;
    float d = b * b - c;
    if (d < 0.0)
        return -1.0;
    if (d > b * b)
        return (-b + sqrt(d));
    return (-b - sqrt(d));
}
#endif
