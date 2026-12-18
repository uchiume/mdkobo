#version 450

// Interpolated values from the vertex shaders
layout(location = 0) in vec2 UV;
layout(location = 1) in vec3 Position_worldspace;
layout(location = 2) in vec3 Normal_worldspace;
layout(location = 3) in vec3 EyeDirection_worldspace;
layout(location = 4) flat in vec4 BaseColor;

// Ouput data
layout(location = 0) out vec4 color;

// Values that stay constant for the whole mesh.
// Same layout as the vertex shader (P and V are per eye).
layout(binding = 0) uniform SceneUniforms {
	mat4 P[2];
	mat4 V[2];
	vec4 CameraPosition[2];	// eye position in world space, per eye
	vec4 AmbientColor;	// rgb : ambient light
	uint LightCount;	// number of lights in the Lights buffer (scene.frag)
};

layout(binding = 1) uniform sampler2D myTextureSampler;

// Lights in world space, with the parameters of the glTF extension KHR_lights_punctual.
// Same layout as GPULight in mdkscene.cpp.
const float LIGHT_DIRECTIONAL = 0.0;
const float LIGHT_POINT = 1.0;
const float LIGHT_SPOT = 2.0;
struct Light {
	vec4 ColorIntensity;	// rgb : color, a : intensity
	vec4 PositionRange;	// xyz : position (point, spot), w : range (0 : infinite)
	vec4 DirectionType;	// xyz : direction the light travels, normalized (directional, spot), w : type
	vec4 Spot;		// x, y : scale and offset of the cone attenuation (spot)
};
layout(std430, binding = 4) readonly buffer Lights {
	Light lights[];
};

// Direction to the light (l, normalized) and the attenuation at a position.
// All differences between the light types are handled here.
float GetLight(Light light, vec3 position, out vec3 l)
{
	if (light.DirectionType.w == LIGHT_DIRECTIONAL)
	{
		l = -light.DirectionType.xyz;
		return 1.0;
	}

	// Point and spot : inverse square law, windowed to 0 at the range
	vec3 toLight = light.PositionRange.xyz - position;
	float distance2 = max(dot(toLight, toLight), 1e-8);
	l = toLight / sqrt(distance2);
	float attenuation = 1.0 / distance2;
	float range = light.PositionRange.w;
	if (range > 0.0)
	{
		float r2 = distance2 / (range * range);
		attenuation *= clamp(1.0 - r2 * r2, 0.0, 1.0);
	}

	if (light.DirectionType.w == LIGHT_SPOT)
	{
		float cone = clamp(dot(light.DirectionType.xyz, -l) * light.Spot.x + light.Spot.y, 0.0, 1.0);
		attenuation *= cone * cone;
	}
	return attenuation;
}

// Light reflected to the eye, for a light of intensity 1.
// n : normal, v : direction to the eye, l : direction to the light (all normalized)
vec3 Shade(vec3 diffuseColor, vec3 specularColor, vec3 n, vec3 v, vec3 l)
{
	float cosTheta = dot(n, l);
	if (cosTheta <= 0.0)
	{
		return vec3(0.0);	// the light is behind the surface
	}
	// Specular : cosine of the angle between the eye and the reflected light
	float cosAlpha = clamp(dot(v, reflect(-l, n)), 0.0, 1.0);
	return diffuseColor * cosTheta + specularColor * pow(cosAlpha, 5.0);
}

void main(){

	// Material properties
	vec4 MaterialColor = texture( myTextureSampler, UV ) * BaseColor;
	vec3 MaterialDiffuseColor = MaterialColor.rgb;
	vec3 MaterialSpecularColor = vec3(0.3,0.3,0.3);

	// Ambient : simulates indirect lighting
	color.rgb = AmbientColor.rgb * MaterialDiffuseColor;

	// Vertices without normals have (0,0,0) and get ambient light only
	if (dot(Normal_worldspace, Normal_worldspace) > 0.0)
	{
		vec3 n = normalize(Normal_worldspace);
		vec3 v = normalize(EyeDirection_worldspace);
		for (uint i = 0; i < LightCount; i++)
		{
			vec3 l;
			float attenuation = GetLight(lights[i], Position_worldspace, l);
			vec3 radiance = lights[i].ColorIntensity.rgb * (lights[i].ColorIntensity.a * attenuation);
			color.rgb += Shade(MaterialDiffuseColor, MaterialSpecularColor, n, v, l) * radiance;
		}
	}

	// Opacity. Used only for transparent objects (blending is off for the others)
	color.a = MaterialColor.a;
}
