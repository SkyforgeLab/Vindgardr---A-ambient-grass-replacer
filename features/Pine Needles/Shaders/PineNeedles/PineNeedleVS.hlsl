#include "Common/FrameBuffer.hlsli"
#include "Common/SharedData.hlsli"

// Must byte-match PineNeedles.h's VSParams struct exactly -- live-adjustable (Settings UI) rather
// than baked shader constants, so needle size can be tuned in-game without a shader recompile.
cbuffer PerFrameCB : register(b0)
{
	float HalfLength;
	float HalfWidth;
	float Transparency;
	float pad0;
}

// Must byte-match PineNeedles.h's (and PineNeedleUpdateCS.hlsl's) Particle struct exactly.
struct Particle
{
	float3 position;
	float3 velocity;
	float3 basisU;
	float3 basisV;
	float3 rotAxis;
	float age;
	float lifetime;
	float omega;
	uint emitterIndex;
	float scale;
	float groundState;
	// Which of the 4 real needle sprite variants (quadrants of a shared 2x2 atlas texture, see
	// PineNeedles.h's needleTextureArraySrv / LoadNeedleTextures) this particle renders with,
	// rolled once at spawn (see PineNeedleUpdateCS.hlsl) -- repurposed from a previously-unused
	// pad float, same byte slot.
	float textureVariant;
	float pad1;
	float pad2;
};
StructuredBuffer<Particle> Particles : register(t0);

// Real needle sprite art (see PineNeedles.h's needleTextureArraySrv / LoadNeedleTextures) sampled
// in PineNeedlePS.hlsl -- the quad built below is a plain rectangle aligned to the particle's own
// world-space basisU (long axis)/basisV (width axis), not a camera-facing billboard, so tumbling
// still produces the edge-on/face-on flashing; the sprite's own alpha channel (not a procedural
// taper) now defines the needle's actual silhouette.
//
// An earlier attempt at real sprite art (a crop of Skyrim's own pine branch texture) used a
// single-mip texture and read as a blurry/aliased smear at particle distance -- LoadNeedleTextures
// generates a full mip chain, which is the actual fix for that, not a retry of the same broken
// loading path. The 4 variants live as quadrants of one shared 2x2 atlas texture (not a
// Texture2DArray) -- see LoadNeedleTextures' comment on why.

static const int ATLAS_COLS = 2;
static const int ATLAS_ROWS = 2;

// How tightly the backlit glow (see Backlight below) concentrates around looking straight at the
// light vs. spreading broadly across the sky -- higher = a smaller, punchier hotspot; lower = a
// broad glow visible across most of a forest whenever it's facing roughly sunward. Raised sharply
// from an earlier 1.1 (tuned for the old flat, quite dark procedural NEEDLE_COLOR, which needed a
// broad glow just to read at all): with the real sprite art's own color already doing the work,
// that broad low-power falloff meant the warm glow was active across most of a sky-facing shot
// (e.g. looking up into a tree at night), overpowering the needle's real green color into a pale
// tan/grey streak. Tightened so it only lights up near-exact alignment with the light direction.
static const float BACKLIGHT_POWER = 4.0;

struct VS_OUTPUT
{
	float4 Position : SV_POSITION;
	// Already remapped into this particle's atlas quadrant (see main() below) -- PineNeedlePS.hlsl
	// just samples this directly, no separate array-slice index needed.
	float2 AtlasUV : TEXCOORD0;
	float Light : TEXCOORD2;
	float Alpha : TEXCOORD3;
	float Backlight : TEXCOORD4;
};

VS_OUTPUT main(uint vertexId
			   : SV_VertexID, uint instanceId
			   : SV_InstanceID)
{
	VS_OUTPUT o;

	Particle p = Particles[instanceId];

	// Plain rectangular quad aligned to basisU (long axis)/basisV (width axis) -- corner UVs
	// (0,0)..(1,1), two triangles (0,1,2 / 3,4,5). The sprite's own alpha channel defines the
	// needle silhouette (including its tip taper), so unlike the old procedural diamond this
	// doesn't need a shape-specific vertex layout.
	float2 corners[6] = {
		float2(0, 0), float2(0, 1), float2(1, 0),
		float2(1, 0), float2(0, 1), float2(1, 1)
	};
	float2 uv = corners[vertexId];
	// -1..1 across each axis, same range the old Along/Across taper math used, so the geometry
	// itself is unchanged -- only the UV output (below) and the pixel shader's use of it are new.
	float alongSigned = uv.x * 2.0 - 1.0;
	float acrossSigned = uv.y * 2.0 - 1.0;

	// Bigger/heavier needles (see PineNeedleUpdateCS.hlsl's p.scale) also read as visibly bigger,
	// not just differently weighted -- same dial driving both.
	float3 worldPos = p.position + p.basisU * (alongSigned * HalfLength * p.scale) + p.basisV * (acrossSigned * HalfWidth * p.scale);

	// p.position is a true absolute world position (from RE::TESObjectREFR::GetPosition() on the
	// CPU side), but FrameBuffer::CameraView expects camera-relative input -- see
	// FrameBuffer.hlsli's "input.WorldPosition.xyz + FrameBuffer::CameraPosAdjust.xyz" convention
	// used the other way round throughout this codebase's other shaders.
	float3 cameraRelativePos = worldPos - FrameBuffer::CameraPosAdjust.xyz;
	float4 viewPos = mul(FrameBuffer::CameraView, float4(cameraRelativePos, 1.0));
	o.Position = mul(FrameBuffer::CameraProj, viewPos);

	// Remap the plain 0..1 quad UV into this particle's own quadrant of the shared 2x2 atlas --
	// variant 0..3 maps to (col,row) = (variant % 2, variant / 2).
	int variant = (int)round(p.textureVariant);
	float2 tileOrigin = float2(variant % ATLAS_COLS, variant / ATLAS_COLS) / float2(ATLAS_COLS, ATLAS_ROWS);
	o.AtlasUV = tileOrigin + uv / float2(ATLAS_COLS, ATLAS_ROWS);

	// Lighting-based volume cue: a needle lying face-on to the light reads brighter than one
	// edge-on, which is what actually sells the tumbling as real 3D rotation instead of a flat
	// sprite spinning in place. Real sun/moon direction (same convention RunGrass.hlsl uses:
	// dot(normal, SharedData::DirLightDirection.xyz), no sign flip needed) instead of a fixed
	// placeholder, so needle shading tracks the actual time of day and weather.
	float3 n = normalize(cross(p.basisU, p.basisV));
	o.Light = saturate(dot(n, SharedData::DirLightDirection.xyz) * 0.5 + 0.5);

	// Backlit glow: dark needles against a dark, cluttered forest background just vanish under
	// normal front-lit shading (a real needle isn't bright enough to read against dense foliage
	// shadow). This isn't that -- it's the classic "dust mote in a sunbeam" cheat: needles glow
	// brightest when the camera is looking roughly toward the sun/moon with the needle in between,
	// regardless of the needle's own orientation, which is exactly the "visible everywhere in the
	// forest" look being chased here, not physically accurate light transport.
	float3 viewDir = normalize(p.position - FrameBuffer::CameraPosAdjust.xyz);
	o.Backlight = pow(saturate(dot(viewDir, SharedData::DirLightDirection.xyz)), BACKLIGHT_POWER);

	// Fade in over the first 10% of life and out over the last 20% -- an abrupt pop/vanish at
	// spawn or death is exactly the "managed, non-abrupt boundary" the reference organic-motion
	// notes call out. A particle with lifetime == 0 (no emitters nearby -- see
	// PineNeedleUpdateCS.hlsl) is fully invisible.
	float lifeT = (p.lifetime > 0.0) ? saturate(p.age / p.lifetime) : 0.0;
	float fadeIn = saturate(lifeT / 0.1);
	float fadeOut = saturate((1.0 - lifeT) / 0.2);
	// Transparency is a live-adjustable global opacity multiplier (0 = fully opaque, the default --
	// see PineNeedlePS.hlsl's hard-cutout silhouette), separate from the brief spawn/death fade.
	o.Alpha = (p.lifetime > 0.0) ? (fadeIn * fadeOut * (1.0 - Transparency)) : 0.0;

	return o;
}
