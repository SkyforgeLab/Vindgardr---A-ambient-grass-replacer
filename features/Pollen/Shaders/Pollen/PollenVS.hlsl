#include "Common/FrameBuffer.hlsli"
#include "Common/SharedData.hlsli"

// Must byte-match Pollen.h's RenderParams struct exactly -- live-adjustable (Settings UI) rather
// than baked shader constants.
cbuffer PerFrameCB : register(b0)
{
	float Time;
	float GlowSize;
	float Brightness;
	float pad0;
}

// Must byte-match Pollen.h's (and PollenUpdateCS.hlsl's) Particle struct exactly. Unlike
// Fireflies (which only ever nudges a fixed spawnCenter with small visual-only noise), position
// here is the real simulated result of PollenUpdateCS.hlsl's wind integration -- no extra wander
// offset added here, the compute shader's own WANDER_ACCEL term already handles that.
struct Particle
{
	float3 position;
	float3 velocity;
	float seed;
	float age;
	float lifetime;
	float brightnessScale;
	float hoverHeight;
	float pad0;
};
StructuredBuffer<Particle> Particles : register(t0);

// How tightly the backlit glint concentrates around looking straight at the sun vs. spreading
// broadly -- higher = a smaller, punchier glint; lower = a broad shimmer visible across most of a
// sunlit field. Tuned tighter than Pine Needles' own backlight (1.1) since pollen should read as
// individual glints catching the light, not a broad glow.
static const float BACKLIGHT_POWER = 2.5;

struct VS_OUTPUT
{
	float4 Position : SV_POSITION;
	float2 LocalUV : TEXCOORD0;
	float BrightnessMul : TEXCOORD1;
	float Alpha : TEXCOORD2;
	float Backlight : TEXCOORD3;
};

VS_OUTPUT main(uint vertexId
			   : SV_VertexID, uint instanceId
			   : SV_InstanceID)
{
	VS_OUTPUT o;

	Particle p = Particles[instanceId];

	// Camera-facing billboard: the view matrix's own right/up rows double as world-space camera
	// basis vectors -- same convention FireflyVS.hlsl already uses, no separate camera-
	// orientation data needed.
	float3 camRight = normalize(FrameBuffer::CameraView[0].xyz);
	float3 camUp = normalize(FrameBuffer::CameraView[1].xyz);

	float2 corners[6] = {
		float2(-1, -1), float2(-1, 1), float2(1, -1),
		float2(1, -1), float2(-1, 1), float2(1, 1)
	};
	float2 corner = corners[vertexId];

	float3 worldPos = p.position + (camRight * corner.x + camUp * corner.y) * GlowSize;

	// p.position is a true absolute world position, but FrameBuffer::CameraView expects
	// camera-relative input -- same convention every other particle shader in this codebase uses.
	float3 cameraRelativePos = worldPos - FrameBuffer::CameraPosAdjust.xyz;
	float4 viewPos = mul(FrameBuffer::CameraView, float4(cameraRelativePos, 1.0));
	o.Position = mul(FrameBuffer::CameraProj, viewPos);

	o.LocalUV = corner;
	o.BrightnessMul = p.brightnessScale * Brightness;

	// Backlit glint: the classic "dust mote in a sunbeam" cheat -- brightest when the camera is
	// looking roughly toward the sun/moon with the particle in between, regardless of the
	// particle's own (nonexistent, pollen has no orientation) facing. Same idiom
	// PineNeedleVS.hlsl already uses for its own backlit glow.
	float3 viewDir = normalize(p.position - FrameBuffer::CameraPosAdjust.xyz);
	o.Backlight = pow(saturate(dot(viewDir, SharedData::DirLightDirection.xyz)), BACKLIGHT_POWER);

	// Fade in/out over the first/last few percent of life -- same "managed, non-abrupt boundary"
	// idiom as Fireflies/Pine Needles. A particle with lifetime == 0 (no grass anchors nearby, or
	// beyond the current day/night-scaled density) is fully invisible.
	float lifeT = (p.lifetime > 0.0) ? saturate(p.age / p.lifetime) : 0.0;
	float fadeIn = saturate(lifeT / 0.08);
	float fadeOut = saturate((1.0 - lifeT) / 0.15);
	o.Alpha = (p.lifetime > 0.0) ? (fadeIn * fadeOut) : 0.0;

	return o;
}
