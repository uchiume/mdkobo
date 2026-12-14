#version 450
#extension GL_EXT_multiview : require

// Input vertex data, different for all executions of this shader.
layout(location = 0) in vec3 vertexPosition_modelspace;
layout(location = 1) in vec2 vertexUV;
layout(location = 2) in vec3 vertexNormal_modelspace;

// Output data ; will be interpolated for each fragment.
layout(location = 0) out vec2 UV;
layout(location = 1) out vec3 Position_worldspace;
layout(location = 2) out vec3 Normal_cameraspace;
layout(location = 3) out vec3 EyeDirection_cameraspace;
layout(location = 4) out vec3 LightDirection_cameraspace;
layout(location = 5) flat out vec4 BaseColor;

// Values that stay constant for the whole mesh.
// P and V are per eye; multiview runs this shader once per eye with gl_ViewIndex = 0 (left) or 1 (right).
layout(binding = 0) uniform SceneUniforms {
	mat4 P[2];
	mat4 V[2];
	vec3 LightPosition_worldspace;
};

// Per-object data (model matrix, material color, ...).
struct ObjectData {
	mat4 M;
	vec4 BaseColor;
	vec4 Sphere;		// bounding sphere in world space (used by culling)
	uvec4 Draw;		// draw command index, first instance slot, model type, indexCount (used by culling)
	vec4 LodSphere;		// MSFT_lod (used by culling)
	vec4 Lod;		// MSFT_lod (used by culling)
};
layout(std430, binding = 2) readonly buffer Objects {
	ObjectData objects[];
};

// Object index of each instance, written by the culling shader. Objects with the same
// geometry are drawn as instances of one indirect draw, whose firstInstance points to
// its list here, so gl_InstanceIndex selects the object.
layout(std430, binding = 3) readonly buffer Instances {
	uint instanceIds[];
};

void main(){

	uint objectIndex = instanceIds[gl_InstanceIndex];
	mat4 M = objects[objectIndex].M;
	BaseColor = objects[objectIndex].BaseColor;
	mat4 PEye = P[gl_ViewIndex];
	mat4 VEye = V[gl_ViewIndex];

	// Output position of the vertex, in clip space : P * V * M * position
	gl_Position =  PEye * VEye * M * vec4(vertexPosition_modelspace,1);
	
	// Position of the vertex, in worldspace : M * position
	Position_worldspace = (M * vec4(vertexPosition_modelspace,1)).xyz;
	
	// Vector that goes from the vertex to the camera, in camera space.
	// In camera space, the camera is at the origin (0,0,0).
	vec3 vertexPosition_cameraspace = ( VEye * M * vec4(vertexPosition_modelspace,1)).xyz;
	EyeDirection_cameraspace = vec3(0,0,0) - vertexPosition_cameraspace;

	// Vector that goes from the vertex to the light, in camera space. M is omitted because the light is in world space.
	vec3 LightPosition_cameraspace = ( VEye * vec4(LightPosition_worldspace,1)).xyz;
	LightDirection_cameraspace = LightPosition_cameraspace + EyeDirection_cameraspace;
	
	// Normal of the the vertex, in camera space
	Normal_cameraspace = mat3(VEye) * (transpose(inverse(mat3(M))) * vertexNormal_modelspace); // Inverse transpose, so that non-uniform scale (glTF nodes) is handled.
	
	// UV of the vertex. No special space for this one.
	UV = vertexUV;
}

