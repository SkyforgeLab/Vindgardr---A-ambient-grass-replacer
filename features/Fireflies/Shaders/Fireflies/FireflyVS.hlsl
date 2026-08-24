#include "Common/FrameBuffer.hlsli"

// Must byte-match Fireflies.h's RenderParams struct exactly -- live-adjustable (Settings UI)
// rather than baked shader constants, so glow size/brightness can be tuned in-game without a
// shader recompile.
cbuffer PerFrameCB : register(b0)
{
	float Time;
	float GlowSize;
	float Brightness;
	float pad0;
}

// Must byte-match Fireflies.h's (and FireflyUpdateCS.hlsl's) Particle struct exactly. No stored
// velocity -- horizontal position is computed here directly from spawnCenter.xy + a wander offset
// derived from seed/Time (see below).
struct Particle
{
	// .xy is the horizontal wander anchor (drifts frame to frame, see FireflyUpdateCS.hlsl). .z
	// is the REAL ground height at spawn (from RE::TES::GetLandHeight via the grass-anchor cache
	// on the CPU side), held fixed for this particle's lifetime.
	float3 spawnCenter;
	float seed;
	float age;
	float lifetime;
	float brightnessScale;
	// Fixed hover height above spawnCenter.z (real ground), rolled once at spawn.
	float heightOffset;
};
StructuredBuffer<Particle> Particles : register(t0);

struct VS_OUTPUT
{
	float4 Position : SV_POSITION;
	float2 LocalUV : TEXCOORD0;
	// 0..1 across each flash cycle -- FireflyPS.hlsl turns this into a short bright pulse with a
	// much longer dark gap, not a continuous breathing glow.
	float FlashPhase : TEXCOORD1;
	float BrightnessMul : TEXCOORD2;
	float Alpha : TEXCOORD3;
};

VS_OUTPUT main(uint vertexId
			   : SV_VertexID, uint instanceId
			   : SV_InstanceID)
{
	VS_OUTPUT o;

	Particle p = Particles[instanceId];

	// Layered-noise wander, computed directly as a position offset (not integrated from a stored
	// velocity) -- real firefly flight reads as self-directed meandering, not blown/falling
	// debris, so there's no force/drag model here at all, unlike Pine Needles. Different
	// frequencies per axis, all salted by this particle's own seed so fireflies don't move in
	// lockstep. The slower, larger-radius terms read as the actual flight path; the faster,
	// smaller ones as the fine erratic flutter real insect flight has on top of its main heading.
	float t = Time + p.seed;
	float3 wander;
	wander.x = sin(t * 0.5 + p.seed * 1.7) * 35.0 + sin(t * 1.9 + p.seed * 0.4) * 12.0;
	wander.y = cos(t * 0.43 + p.seed * 2.1) * 35.0 + cos(t * 2.3 + p.seed * 0.9) * 12.0;
	// Gentle vertical bob, smaller amplitude than the horizontal wander -- a firefly drifts side
	// to side more than it bounces up and down.
	wander.z = sin(t * 0.7 + p.seed * 3.3) * 15.0;

	float3 worldCenter = float3(p.spawnCenter.xy, p.spawnCenter.z + p.heightOffset) + wander;

	// Camera-facing billboard: the view matrix's own right/up rows double as world-space camera
	// basis vectors (CameraView row 0 = world-space right, row 1 = world-space up -- standard
	// billboarding trick, no separate camera-orientation data needed).
	float3 camRight = normalize(FrameBuffer::CameraView[0].xyz);
	float3 camUp = normalize(FrameBuffer::CameraView[1].xyz);

	float2 corners[6] = {
		float2(-1, -1), float2(-1, 1), float2(1, -1),
		float2(1, -1), float2(-1, 1), float2(1, 1)
	};
	float2 corner = corners[vertexId];

	float3 worldPos = worldCenter + (camRight * corner.x + camUp * corner.y) * GlowSize;

	// worldCenter is a true absolute world position, but FrameBuffer::CameraView expects
	// camera-relative input -- same convention PineNeedleVS.hlsl uses.
	float3 cameraRelativePos = worldPos - FrameBuffer::CameraPosAdjust.xyz;
	float4 viewPos = mul(FrameBuffer::CameraView, float4(cameraRelativePos, 1.0));
	o.Position = mul(FrameBuffer::CameraProj, viewPos);

	o.LocalUV = corner;

	// Per-particle flash period so fireflies don't blink in unison -- real fireflies flash on
	// their own rhythm, not synchronized (a few species do sync, but that reads as artificial for
	// a generic ambient effect).
	float flashPeriod = 2.0 + frac(p.seed * 0.6180339887) * 1.8;
	o.FlashPhase = frac((Time + p.seed * 13.0) / flashPeriod);

	o.BrightnessMul = p.brightnessScale * Brightness;

	// Fade in/out over the first/last few percent of life, same "managed, non-abrupt boundary"
	// idiom as Pine Needles, just a much shorter window since a firefly's spawn/despawn should
	// read as quick, not a slow materialize.
	float lifeT = (p.lifetime > 0.0) ? saturate(p.age / p.lifetime) : 0.0;
	float fadeIn = saturate(lifeT / 0.05);
	float fadeOut = saturate((1.0 - lifeT) / 0.1);
	o.Alpha = (p.lifetime > 0.0) ? (fadeIn * fadeOut) : 0.0;

	return o;
}
