#version 450

layout(location = 0) in vec3 a_position;
layout(location = 1) in vec4 a_color;
layout(location = 2) in vec2 a_uv;

layout(location = 0) out vec4 v_color;
layout(location = 1) out vec2 v_uv;
layout(location = 2) out float v_additive;

layout(push_constant) uniform Push
{
	mat4 u_viewProj;
	vec4 u_uvBounds;
	int u_useTexture;
	int u_clampUvEnabled;
	int u_mixedBlend;
	int _pad;
} pc;

void main()
{
	v_color = a_color;
	v_uv = a_uv;
	v_additive = a_position.z;
	gl_Position = pc.u_viewProj * vec4(a_position.xy, 0.0, 1.0);
}
