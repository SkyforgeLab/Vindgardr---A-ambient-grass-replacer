#include "Common/Color.hlsli"
#include "Common/FrameBuffer.hlsli"
#include "Common/GBuffer.hlsli"
#include "Common/Math.hlsli"
#include "Common/MotionBlur.hlsli"
#include "Common/Permutation.hlsli"
#include "Common/Random.hlsli"
#include "Common/SharedData.hlsli"

#define DEFERRED

#ifdef GRASS_LIGHTING
#	define GRASS
#endif  // GRASS_LIGHTING

#if !defined(DYNAMIC_CUBEMAPS) && defined(IBL)
#	undef IBL
#endif

struct VS_INPUT
{
	float4 Position: POSITION0;
	float2 TexCoord: TEXCOORD0;
	float4 Normal: NORMAL0;
	float4 Color: COLOR0;
	float4 InstanceData1: TEXCOORD4;
	float4 InstanceData2: TEXCOORD5;
	float4 InstanceData3: TEXCOORD6;
	float4 InstanceData4: TEXCOORD7;
};

#ifdef GRASS_LIGHTING
struct VS_OUTPUT
{
	float4 HPosition: SV_POSITION0;
	float4 Color: COLOR0;
	float VertexMult: COLOR1;
	float3 TexCoord: TEXCOORD0;
	float3 ViewSpacePosition: TEXCOORD1;
#	if defined(RENDER_DEPTH)
	float2 Depth: TEXCOORD2;
#	endif  // RENDER_DEPTH
	float4 WorldPosition: POSITION1;
	float4 PreviousWorldPosition: POSITION2;
	float4 VertexNormal: POSITION4;
};
#else
struct VS_OUTPUT
{
	float4 HPosition: SV_POSITION0;
	float4 Color: COLOR0;
	float VertexMult: COLOR1;
	float3 TexCoord: TEXCOORD0;
	float4 AmbientColor: TEXCOORD1;
	float3 ViewSpacePosition: TEXCOORD2;
#	if defined(RENDER_DEPTH)
	float2 Depth: TEXCOORD3;
#	endif  // RENDER_DEPTH
	float4 WorldPosition: POSITION1;
	float4 PreviousWorldPosition: POSITION2;
};
#endif

cbuffer PerGeometry : register(
#ifdef VSHADER
						  b2
#else
						  b3
#endif
					  )
{
	row_major float4x4 WorldViewProj : packoffset(c0);
	row_major float4x4 WorldView : packoffset(c4);
	row_major float4x4 World : packoffset(c8);
	row_major float4x4 PreviousWorld : packoffset(c12);
	float4 FogNearColor : packoffset(c16);
	float3 WindVector : packoffset(c17);
	float WindTimer : packoffset(c17.w);
	float3 DirLightDirection : packoffset(c18);
	float PreviousWindTimer : packoffset(c18.w);
	float3 DirLightColor : packoffset(c19);
	float AlphaParam1 : packoffset(c19.w);
	float3 AmbientColor : packoffset(c20);
	float AlphaParam2 : packoffset(c20.w);
	float3 ScaleMask : packoffset(c21);
	float ShadowClampValue : packoffset(c21.w);
}

#ifdef VSHADER

#	ifdef GRASS_COLLISION
#		include "GrassCollision\\GrassCollision.hlsli"
#	endif  // GRASS_COLLISION

#	ifdef WIND_FIELD
#		include "WindField\\WindField.hlsli"
#	endif  // WIND_FIELD

cbuffer cb7 : register(b7)
{
	float4 cb7[1];
}

cbuffer cb8 : register(b8)
{
	float4 cb8[240];
}

// Calculate wind displacement for a grass vertex
float3 CalculateWindDisplacement(VS_INPUT input, float windTimer)
{
	float2 windDirRaw = WindVector.xy;
	float windDirLen = length(windDirRaw);
	float2 windDir = windDirLen > 1e-5 ? windDirRaw / windDirLen : float2(1, 0);

	// Deliberately NOT transformed by World: World is set up camera/render-origin-relative
	// (typical for a large open world, to avoid float precision loss far from the origin),
	// so mul(World, ...) drifts every frame the camera moves -- confirmed in-game as wind
	// speed that tracks player movement speed instead of real time. Raw InstanceData1.xy is
	// stable across frames (matches vanilla's own approach); the tradeoff is a phase that
	// isn't perfectly continuous across different instance/draw-call batches.
	//
	// This blade's own true position within the tuft, not just the tuft's single shared origin:
	// every blade in a tuft used to sample the wind field (bend, traveling eddies, direction
	// turbulence) at the exact same worldPositionXY (the instance's own InstanceData1.xy), which
	// is a harmless approximation while the tuft's spread is small relative to the wind field's
	// own scale (today's TUFT_RADIUS=32 vs. an 8192-unit field), but breaks down for any future
	// wider tuft: blades meters apart would all read the wind at one single point, regardless of
	// where they actually stand. Same rotate+scale math as GetMSPosition's own instancePosition
	// (dot InstanceData2/3 against the scaled local vertex position) gives this blade's real
	// offset from the tuft origin, in the same render-origin-relative space as InstanceData1.xy.
	float3 scaledLocalPos = input.Position.xyz * (input.InstanceData4.yyy * ScaleMask.xyz + float3(1, 1, 1));
	float2 instanceOffsetXY = float2(dot(input.InstanceData2.xyz, scaledLocalPos), dot(input.InstanceData3.xyz, scaledLocalPos));
	float2 worldPositionXY = input.InstanceData1.xy + instanceOffsetXY;

	// Per-blade phase offset: every blade in a tuft currently shares the exact same
	// worldPositionXY (the tuft's single InstanceData1.xy), so without this every blade in the
	// tuft would sway and flutter in perfect lockstep. An earlier attempt derived this from the
	// blade's own local vertex position (hashed/quantized) instead of baked mesh data, but each
	// blade's baked-in rest-pose lean (generate_grass_tuft.py's CURVE_AMOUNT) drifts a blade's own
	// root-to-tip position by more than the average spacing *between* different blades in the same
	// tuft -- no quantization grid could separate different blades while still keeping one blade's
	// own root and tip together, which tore blades into jagged shards. Vertex color's RGB channels
	// are otherwise always baked flat white (see generate_grass_tuft.py) so they carry zero visual
	// tint information today -- repurposed here to carry two true per-blade random values straight
	// from Blender instead, constant across every vertex of one blade by construction. (The VS's
	// `vsout.Color.xyz` forwards a hardcoded (1,1,1) instead of this raw input from here on, so the
	// actual rendered tint is unaffected.)
	// Flutter phase gets a full per-blade random offset -- it was never meant to read as a
	// spatially coherent wave, just independent fast wobbling, unlike bend (see below), which now
	// gets its own genuine traveling-wave coherence straight from WindFieldUpdateCS.hlsl's
	// traveling-eddy forcing and needs no per-blade phase nudge of its own.
	float flutterPhaseOffset = input.Color.g * Math::TAU;
	// Only used by the no-WIND_FIELD fallback path below, which has no compute-shader-driven wave
	// of its own to fall back on.
	float fallbackPhaseOffset = (input.Color.r - 0.5) * Math::TAU;

	// Hoisted above the branch below: both paths need this blade's height fraction (which chain
	// node to sample, or which point along the plain arc formula), and the approximate blade
	// height any sampled/computed offset needs to be measured against.
	float t = saturate(input.Color.w);
	// Deliberately 110 world units, matching the wind chain's own calibrated scale
	// (CHAIN_APPROX_BLADE_HEIGHT in WindFieldUpdateCS.hlsl) -- this used to be a plain guess that
	// was ~2.4x too tall relative to the mesh (measured off the borrowed reference NIF at ~46.4
	// units), which caused an obvious "chewing gum" stretch once the mesh started sampling
	// meaningfully different points along the chain per ring. Rather than shrink the chain to
	// match a ~46-unit blade, generate_grass_tuft.py's blade size constants were scaled *up* by
	// the same 110/46 ratio instead, so the custom grass is deliberately taller than the
	// (unscaled) reference grass it replaces. Must match CHAIN_APPROX_BLADE_HEIGHT exactly.
	const float kApproxBladeHeight = 44.6;

#	ifdef WIND_FIELD
	// Global prevailing wind direction: drifts toward a new random heading every couple of
	// in-game hours instead of following the engine's own WindVector, which can sit at one fixed
	// heading for a very long time depending on the current weather -- gusts varied locally, but
	// the *prevailing* direction itself never actually changed. Tied to in-game time (not real
	// time) so the interval stays consistent regardless of the game's time-scale setting.
	// Continuously eased from the current target heading toward the next one across that same
	// window (smoothstep, shortest angular path) rather than snapping instantly at each interval
	// boundary -- real prevailing wind direction drifts, it doesn't teleport. Must match
	// WindFieldUpdateCS.hlsl's identical derivation exactly (independently re-derived there rather
	// than passed over, but from the same GameHoursPassed value both shaders already share).
	const float kWindChangeIntervalHours = 2.0;
	float windPeriodT = WindField::GameHoursPassed / kWindChangeIntervalHours;
	uint windPeriodIndex = (uint)floor(windPeriodT);
	float windPeriodFrac = windPeriodT - windPeriodIndex;
	uint windHashA = Random::murmur3(uint3(windPeriodIndex, 0, 0), 0xA5A5A5A5u);
	uint windHashB = Random::murmur3(uint3(windPeriodIndex + 1, 0, 0), 0xA5A5A5A5u);
	float windAngleA = (windHashA / 4294967295.0) * Math::TAU;
	float windAngleB = (windHashB / 4294967295.0) * Math::TAU;
	float windAngleDelta = windAngleB - windAngleA;
	windAngleDelta -= Math::TAU * round(windAngleDelta / Math::TAU);  // shortest path, not the long way around
	float windRandomAngle = windAngleA + windAngleDelta * smoothstep(0.0, 1.0, windPeriodFrac);
	windDir = float2(cos(windRandomAngle), sin(windRandomAngle));

	// The raw wind force (not bend velocity -- see WindFieldUpdateCS.hlsl for why) driving tip flutter below.
	float windForce = WindField::SampleFlutterEnergy(worldPositionXY);

	// Local direction turbulence: real gusts don't all come from exactly the same heading -- an
	// eddy or obstacle can send a pocket of air a noticeably different way, which is what actually
	// reads as turbulence where it meets the prevailing wind. A separate noise field (different
	// scale and seed from the strength/pace fields above, so direction turbulence isn't just a
	// copy of strength turbulence) rotates the wind direction locally instead of leaving every
	// blade on the map point exactly the same way. Kept separate from windDir (the prevailing
	// direction the traveling eddies themselves march along in WindFieldUpdateCS.hlsl) so that
	// axis stays consistent instead of getting distorted by the same local rotation.
	const float kDirNoiseScale = 1.0 / 3000.0;
	const float kDirAnimSpeed = 0.05;
	const float kMaxDirOffset = 2.4;  // radians, deliberately overshot (~137 degrees) for calibration
	float dirNoise = Random::perlinNoise(float3(worldPositionXY * kDirNoiseScale, WindField::Time * kDirAnimSpeed), 0x1234ABCDu);
	float angleOffset = dirNoise * kMaxDirOffset;
	float cosA = cos(angleOffset);
	float sinA = sin(angleOffset);
	float2 localWindDir = float2(windDir.x * cosA - windDir.y * sinA, windDir.x * sinA + windDir.y * cosA);

	// This blade's actual chain shape (WindFieldUpdateCS.hlsl's CHAIN_SEGMENTS), sampled directly
	// -- not a formula evaluated from one shared bend angle. A real connected chain, where each
	// node has its own inertia and only loosely follows its neighbor, is what can show a genuine
	// S while a gust is still propagating from root to tip; one scalar plugged into an arc formula
	// (the old approach, kept below for the no-WIND_FIELD fallback, which has no compute-shader
	// chain to sample) can only ever change how *fast* the curve turns, never which way.
	float2 chainPos = WindField::SampleChainPosition(worldPositionXY, t);
	float horizontalOffset = chainPos.x;
	float verticalOffset = chainPos.y - t * kApproxBladeHeight;
#	else
	// Fallback when the Wind Field feature is unavailable: single clean sine instead of
	// vanilla's nested sin(sin())/cos(cos()) flutter shape, which reads as jagged/mechanical
	// at the amplitude needed for a visible traveling wave.
	const float kWaveFrequency = 0.056;  // radians per unit (~4m wavelength)
	const float kWaveSpeed = 0.4;        // radians per second, roughly matches vanilla's cadence
	float phase = dot(worldPositionXY, windDir) * kWaveFrequency - windTimer * kWaveSpeed + fallbackPhaseOffset;
	float bend = 0.5 + 0.5 * sin(phase);
	float windForce = abs(cos(phase)) * kWaveSpeed;  // rate of change of bend, same role as the spring's velocity above
	float2 localWindDir = windDir;  // no direction-turbulence data source in the fallback path

	// Constant-curvature bend: treats the blade above this vertex as an arc of a circle (radius
	// = height / bend angle) instead of shifting each vertex sideways independently -- no chain
	// simulation exists in this fallback path, so this stays the old single-bend-angle arc.
	const float kMaxBendAngle = 1.484;  // radians at full strength (target=1), ~85 degrees
	float thetaMax = kMaxBendAngle * bend;
	// A circular arc's height above the root is radius*sin(localTheta) -- positive for any angle
	// under 180 degrees, but past that sin() goes negative and the tip curls back down *below*
	// the root, i.e. into the ground. A real bent blade can't do that; once it would bend past
	// flat, the ground itself stops it. Clamping the overall angle to 180 degrees keeps the whole
	// arc's height non-negative everywhere along the blade, for any gust strength.
	thetaMax = clamp(thetaMax, -Math::PI, Math::PI);
	float thetaMaxSafe = abs(thetaMax) < 1e-3 ? (thetaMax >= 0.0 ? 1e-3 : -1e-3) : thetaMax;  // avoid a 0/0 at rest
	float radius = kApproxBladeHeight / thetaMaxSafe;
	float localTheta = thetaMaxSafe * t;
	float horizontalOffset = radius * (1.0 - cos(localTheta));
	float verticalOffset = radius * sin(localTheta) - t * kApproxBladeHeight;
#	endif  // WIND_FIELD

	// Tip flutter: a flexible rod under load doesn't just bend -- its higher-frequency modes get
	// excited too, so the last few segments near the tip develop a fast secondary wobble the rest
	// of the blade doesn't share. Weighted far more steeply toward the tip than the primary bend
	// (pow 6 vs squared) so it's invisible except in the last ~20% of the blade, and runs on the
	// engine's own fast clock rather than our slow gust field. Driven by windForce (how hard the
	// blade is being actively pushed right now), not by bend (how far it happens to be displaced)
	// -- a blade resting at a strong, steady bend should go quiet, while one actively snapping
	// into or out of a gust should flutter, regardless of its current displacement.
	const float kFlutterSpeed = 30.0;        // radians per second -- much faster than any gust cycle
	const float kFlutterSpatialFreq = 0.22;  // radians per unit, so neighboring tufts aren't in lockstep
	// Radians per unit of Color.w: without this, every vertex in the tip zone shares the same
	// phase and the whole tip just swings as one rigid piece. Adding a per-height term instead
	// staggers neighboring segments out of phase with each other, so the tip's silhouette itself
	// ripples into several small bends (like a whip's higher vibration modes) instead of tracing
	// one smooth curve.
	const float kFlutterHeightFreq = 40.0;
	const float kFlutterAmplitude = 2.0;    // world units, at full force and full tip weight
	const float kFlutterForceScale = 0.10;  // normalizes the spring's raw velocity units into roughly 0..1
	float tipWeight = pow(t, 6.0);
	float windForceNorm = saturate(windForce * kFlutterForceScale);
	float flutterPhase = windTimer * kFlutterSpeed + dot(worldPositionXY, windDir) * kFlutterSpatialFreq + t * kFlutterHeightFreq + flutterPhaseOffset;
	float2 flutterDir = float2(-localWindDir.y, localWindDir.x);  // perpendicular to this blade's own local lean, for a less linear wobble
	float flutterPower = kFlutterAmplitude * tipWeight * windForceNorm * sin(flutterPhase);

	float2 horizontalDelta = localWindDir * horizontalOffset + flutterDir * flutterPower;
	return float3(horizontalDelta, verticalOffset);
}

#	ifdef GRASS_LIGHTING
float4 GetMSPosition(VS_INPUT input, float3x3 world3x3)
#	else
float4 GetMSPosition(VS_INPUT input)
#	endif
{
	float3 inputPosition = input.Position.xyz * (input.InstanceData4.yyy * ScaleMask.xyz + float3(1, 1, 1));

#	ifdef GRASS_LIGHTING
	float3 transformedPosition = mul(world3x3, inputPosition);
	float4 msPosition;
	msPosition.xyz = input.InstanceData1.xyz + transformedPosition;
#	else
	float3 instancePosition;
	instancePosition.z = dot(
		float3(input.InstanceData4.x, input.InstanceData2.w, input.InstanceData3.w), inputPosition);
	instancePosition.x = dot(input.InstanceData2.xyz, inputPosition);
	instancePosition.y = dot(input.InstanceData3.xyz, inputPosition);

	float4 msPosition;
	msPosition.xyz = input.InstanceData1.xyz + instancePosition;
#	endif
	msPosition.w = 1;

	return msPosition;
}

#	ifdef GRASS_LIGHTING
VS_OUTPUT main(VS_INPUT input)
{
	VS_OUTPUT vsout;

	float3x3 world3x3 = float3x3(input.InstanceData2.xyz, input.InstanceData3.xyz, float3(input.InstanceData4.x, input.InstanceData2.w, input.InstanceData3.w));

	float4 msPosition = GetMSPosition(input, world3x3);

	float3 windDisplacement = CalculateWindDisplacement(input, WindTimer);
	float3 previousWindDisplacement = CalculateWindDisplacement(input, PreviousWindTimer);

#		ifdef GRASS_COLLISION
	float3 displacement, previousDisplacement;
	GrassCollision::GetDisplacedPosition(input, msPosition.xyz, displacement, previousDisplacement);
	msPosition.xyz += displacement;
#		endif  // GRASS_COLLISION

	msPosition.xyz += windDisplacement;

	float4 projSpacePosition = mul(WorldViewProj, msPosition);
	vsout.HPosition = projSpacePosition;

#		if defined(RENDER_DEPTH)
	vsout.Depth = projSpacePosition.zw;
#		endif  // RENDER_DEPTH

	float perInstanceFade = dot(cb8[(asuint(cb7[0].x) >> 2)].xyzw, Math::IdentityMatrix[(asint(cb7[0].x) & 3)].xyzw);

	float distanceFade = 1 - saturate((length(projSpacePosition.xyz) - AlphaParam1) / AlphaParam2);

	// Note: input.Color.w is used for wind speed, input.Color.xy for the per-blade wind phase
	// offset (see CalculateWindDisplacement) -- neither is a tint, so forward a flat white
	// instead of the raw input here (matches the mesh's actual baked tint, which was always
	// flat white before those channels were repurposed).
	// Note: input.Color.w is used for wind speed, input.Color.xy for the per-blade wind phase
	// offset (see CalculateWindDisplacement) -- neither is a tint, so forward a flat white
	// instead of the raw input here (matches the mesh's actual baked tint, which was always
	// flat white before those channels were repurposed).
	vsout.Color.xyz = float3(1.0, 1.0, 1.0);
	vsout.Color.w = distanceFade * perInstanceFade;
	vsout.VertexMult = input.InstanceData1.w;

	vsout.TexCoord.xy = input.TexCoord.xy;
	vsout.TexCoord.z = FogNearColor.w;

	vsout.ViewSpacePosition = mul(WorldView, msPosition).xyz;
	vsout.WorldPosition = mul(World, msPosition);

	float4 previousMsPosition = GetMSPosition(input, world3x3);

#		ifdef GRASS_COLLISION
	previousMsPosition.xyz += previousDisplacement;
#		endif  // GRASS_COLLISION

	previousMsPosition.xyz += previousWindDisplacement;

	vsout.PreviousWorldPosition = mul(PreviousWorld, previousMsPosition);

	// Vertex normal needs to be transformed to world-space for lighting calculations.
	vsout.VertexNormal.xyz = mul(world3x3, input.Normal.xyz * 2.0 - 1.0);
	vsout.VertexNormal.w = input.Color.w;

	return vsout;
}
#	else
VS_OUTPUT main(VS_INPUT input)
{
	VS_OUTPUT vsout;

	float4 msPosition = GetMSPosition(input);

	float3 windDisplacement = CalculateWindDisplacement(input, WindTimer);
	float3 previousWindDisplacement = CalculateWindDisplacement(input, PreviousWindTimer);

#		ifdef GRASS_COLLISION
	float3 displacement, previousDisplacement;
	GrassCollision::GetDisplacedPosition(input, msPosition.xyz, displacement, previousDisplacement);
	msPosition.xyz += displacement;
#		endif  // GRASS_COLLISION

	msPosition.xyz += windDisplacement;

	float4 projSpacePosition = mul(WorldViewProj, msPosition);
	vsout.HPosition = projSpacePosition;

#		if defined(RENDER_DEPTH)
	vsout.Depth = projSpacePosition.zw;
#		endif  // RENDER_DEPTH

	float3 instanceNormal = float3(input.InstanceData2.z, input.InstanceData3.zw);
	float dirLightAngle = dot(DirLightDirection.xyz, instanceNormal);
	// input.Color.xy now carries the per-blade wind phase offset, not a tint -- flat white here
	// matches the mesh's actual baked tint from before those channels were repurposed.
	float3 diffuseMultiplier = input.InstanceData1.www * float3(1.0, 1.0, 1.0);

	float perInstanceFade = dot(cb8[(asuint(cb7[0].x) >> 2)].xyzw, Math::IdentityMatrix[(asint(cb7[0].x) & 3)].xyzw);

	float distanceFade = 1 - saturate((length(projSpacePosition.xyz) - AlphaParam1) / AlphaParam2);

	vsout.Color.xyz = float3(1.0, 1.0, 1.0);
	vsout.Color.w = distanceFade * perInstanceFade;
	vsout.VertexMult = input.InstanceData1.w;

	vsout.TexCoord.xy = input.TexCoord.xy;
	vsout.TexCoord.z = FogNearColor.w;

	vsout.AmbientColor.xyz = input.InstanceData1.www * AmbientColor.xyz;
	vsout.AmbientColor.w = ShadowClampValue;

	vsout.ViewSpacePosition = mul(WorldView, msPosition).xyz;
	vsout.WorldPosition = mul(World, msPosition);

	float4 previousMsPosition = GetMSPosition(input);

#		ifdef GRASS_COLLISION
	previousMsPosition.xyz += previousDisplacement;
#		endif  // GRASS_COLLISION

	previousMsPosition.xyz += previousWindDisplacement;

	vsout.PreviousWorldPosition = mul(PreviousWorld, previousMsPosition);

	return vsout;
}

#	endif

#endif  // VSHADER

typedef VS_OUTPUT PS_INPUT;

#ifdef GRASS_LIGHTING
struct PS_OUTPUT
{
#	if defined(RENDER_DEPTH)
	float4 PS: SV_Target0;
#	else
	float4 Diffuse: SV_Target0;
	float2 MotionVectors: SV_Target1;
	float4 NormalGlossiness: SV_Target2;
	float4 Albedo: SV_Target3;
	float4 Specular: SV_Target4;
	float4 Masks: SV_Target6;
	float4 Masks2: SV_Target7;
#	endif      // RENDER_DEPTH
};
#else
struct PS_OUTPUT
{
#	if defined(RENDER_DEPTH)
	float4 PS: SV_Target0;
#	else
	float4 Diffuse: SV_Target0;
	float2 MotionVectors: SV_Target1;
	float4 Normal: SV_Target2;
	float4 Albedo: SV_Target3;
	float4 Masks: SV_Target6;
	float4 Masks2: SV_Target7;
#	endif
};
#endif

#ifdef PSHADER
SamplerState SampBaseSampler : register(s0);
SamplerState SampShadowMaskSampler : register(s1);



Texture2D<float4> TexBaseSampler : register(t0);
Texture2D<float4> TexShadowMaskSampler : register(t1);

cbuffer PerFrame : register(b0)
{
	float4 cb0_1[2] : packoffset(c0);
	float4 VPOSOffset : packoffset(c2);
	float4 cb0_2[7] : packoffset(c3);
}



cbuffer AlphaTestRefCB : register(b11)
{
	float AlphaTestRefRS : packoffset(c0);
}

#	if defined(SCREEN_SPACE_SHADOWS)
#		include "ScreenSpaceShadows/ScreenSpaceShadows.hlsli"
#	endif

#	if defined(LIGHT_LIMIT_FIX)
#		include "LightLimitFix/LightLimitFix.hlsli"
#	endif

#	if defined(ISL) && defined(LIGHT_LIMIT_FIX)
#		include "InverseSquareLighting/InverseSquareLighting.hlsli"
#	endif

#	define SampColorSampler SampBaseSampler

#	if defined(SKYLIGHTING)
#		define SKYLIGHTING_SHADOW_VIS
#	endif

#	if defined(DYNAMIC_CUBEMAPS)
#		include "DynamicCubemaps/DynamicCubemaps.hlsli"
#	endif

#	if defined(SKYLIGHTING)
#		include "Skylighting/Skylighting.hlsli"
#	endif

#	if defined(IBL)
#		include "IBL/IBL.hlsli"
#	endif

#	if defined(EXP_HEIGHT_FOG)
#		include "ExponentialHeightFog/ExponentialHeightFog.hlsli"
#	endif

#	define LinearSampler SampBaseSampler

#	include "Common/ShadowSampling.hlsli"
#	ifdef GRASS_LIGHTING
#		include "GrassLighting/GrassLighting.hlsli"

float GetSoftLightMultiplier(float angle, float rolloff)
{
	float softLight = saturate((rolloff + angle) / (1 + rolloff));
	float arg1 = (softLight * softLight) * (3 - 2 * softLight);
	float clampedAngle = saturate(angle);
	float arg2 = (clampedAngle * clampedAngle) * (3 - 2 * clampedAngle);
	return saturate(arg1 - arg2);
}

PS_OUTPUT main(PS_INPUT input, bool frontFace : SV_IsFrontFace)
{
	PS_OUTPUT psout = (PS_OUTPUT)0;

#		if defined(SKYLIGHTING_SHADOW_VIS)
	float skylightingShadowVisibility = 1.0;
#		endif

	float x;
	float y;
	TexBaseSampler.GetDimensions(x, y);

	float3 complexTest = TexBaseSampler.Load(int3(0, int(y) - 1, 0)).xyz * 2.0 - 1.0;
	float complexLength = length(complexTest);
	bool complex = abs(complexLength - 1.0) < SharedData::grassLightingSettings.ComplexGrassThreshold;

	float4 baseColor;
	if (complex) {
		baseColor = TexBaseSampler.SampleBias(SampBaseSampler, float2(input.TexCoord.x, input.TexCoord.y * 0.5), SharedData::MipBias);
	} else {
		baseColor = TexBaseSampler.SampleBias(SampBaseSampler, input.TexCoord.xy, SharedData::MipBias);
	}

	baseColor.xyz = Color::Diffuse(baseColor.xyz);

#		if defined(RENDER_DEPTH)
	float diffuseAlpha = input.Color.w * baseColor.w;
	if ((diffuseAlpha - AlphaTestRefRS) < 0) {
		discard;
	}
#		endif  // RENDER_DEPTH || DO_ALPHA_TEST

#		if defined(RENDER_DEPTH)
	// Depth
	psout.PS.xyz = input.Depth.xxx / input.Depth.yyy;
	psout.PS.w = diffuseAlpha;
#		else
	if (SharedData::lodBlendingSettings.DisableTerrainVertexColors)
		input.Color.xyz = 1;

	float4 specColor = complex ? TexBaseSampler.SampleBias(SampBaseSampler, float2(input.TexCoord.x, 0.5 + input.TexCoord.y * 0.5), SharedData::MipBias) : 1;

	psout.MotionVectors = MotionBlur::GetSSMotionVector(input.WorldPosition, input.PreviousWorldPosition);

	float3 viewDirection = -normalize(input.WorldPosition.xyz);
	float3 normal = normalize(input.VertexNormal.xyz);

	float3 viewPosition = mul(FrameBuffer::CameraView, float4(input.WorldPosition.xyz, 1)).xyz;
	float2 screenUV = FrameBuffer::ViewToUV(viewPosition);
	float screenNoise = Random::InterleavedGradientNoise(input.HPosition.xy, SharedData::FrameCount);

	// Swaps direction of the backfaces otherwise they seem to get lit from the wrong direction.
	if (!(Permutation::ExtraShaderDescriptor & Permutation::ExtraFlags::GrassSphereNormal))
		if (!frontFace)
			normal = -normal;

	float3x3 tbn = 0;

	if (complex)
	{
		float3 normalColor = GrassLighting::TransformNormal(specColor.xyz);
		// world-space -> tangent-space -> world-space.
		// This is because we don't have pre-computed tangents.
		tbn = GrassLighting::CalculateTBN(normal, -input.WorldPosition.xyz, input.TexCoord.xy);
		normal = normalize(mul(normalColor, tbn));
	}

	if (!complex || SharedData::grassLightingSettings.OverrideComplexGrassSettings)
		baseColor.xyz *= SharedData::grassLightingSettings.BasicGrassBrightness;

	float llDirLightMult = (SharedData::linearLightingSettings.enableLinearLighting && !SharedData::linearLightingSettings.isDirLightLinear) ? SharedData::linearLightingSettings.dirLightMult : 1.0f;
	float3 dirLightColor = Color::DirectionalLight(SharedData::DirLightColor.xyz / max(llDirLightMult, 1e-5), SharedData::linearLightingSettings.isDirLightLinear) * llDirLightMult;
	float3 dirLightColorMultiplier = 1;

#			if defined(EXP_HEIGHT_FOG)
	if (SharedData::exponentialHeightFogSettings.enabled) {
		dirLightColor *= ExponentialHeightFog::GetSunlightFogAttenuation(input.WorldPosition.xyz, FrameBuffer::CameraPosAdjust.xyz);
	}
#			endif

	float dirLightAngle = dot(normal, SharedData::DirLightDirection.xyz);

	float4 shadowColor = TexShadowMaskSampler.Load(int3(input.HPosition.xy, 0));

	// Apply world shadow (terrain shadows, cloud shadows) directly to light color
	if (!SharedData::InInterior)
		dirLightColor *= ShadowSampling::GetWorldShadow(input.WorldPosition.xyz, FrameBuffer::CameraPosAdjust.xyz);

	float dirDetailedShadow = 1.0;

	if (!SharedData::InInterior)
		dirDetailedShadow *= shadowColor.x;

#			if defined(SCREEN_SPACE_SHADOWS)
	if (!SharedData::InInterior && dirLightAngle >= 0.0)
		dirDetailedShadow *= ScreenSpaceShadows::GetScreenSpaceShadow(input.HPosition.xyz, screenUV, screenNoise);
#			endif  // SCREEN_SPACE_SHADOWS

	float3 diffuseColor = 0;
	float3 specularColor = 0;

	float3 lightsDiffuseColor = 0;
	float3 lightsSpecularColor = 0;

	dirLightColor *= dirLightColorMultiplier;

	float softLightRolloff = saturate(input.VertexNormal.w * 10.0) * SharedData::grassLightingSettings.SubsurfaceScatteringAmount * 2.0;

	lightsDiffuseColor += dirLightColor * dirDetailedShadow * saturate(dirLightAngle) * Color::VanillaNormalization();

	float3 vertexColor = Color::ColorToLinear(input.Color.xyz);
	float vertexAO = max(max(vertexColor.r, vertexColor.g), vertexColor.b);
	vertexColor /= max(vertexAO, EPSILON_DIVISION);

#				if defined(SKYLIGHTING)
	float3 positionMSSkylight = input.WorldPosition.xyz;
	sh2 skylightingSH = Skylighting::Sample(positionMSSkylight, normal
#					if defined(SKYLIGHTING_SHADOW_VIS)
		, skylightingShadowVisibility
#					endif
	);
	float skylightingDiffuse = Skylighting::GetSkylightingDiffuse(skylightingSH, positionMSSkylight, normal, vertexAO);
#				endif  // SKYLIGHTING

	float3 albedo = baseColor.xyz * vertexColor;

	float dirSoftShadow = dirDetailedShadow;
#				if defined(SKYLIGHTING_SHADOW_VIS)
	dirSoftShadow = skylightingShadowVisibility;
#				endif

	float3 subsurfaceColor = dirLightColor * dirSoftShadow * (GetSoftLightMultiplier(dirLightAngle, softLightRolloff)) * Color::VanillaNormalization();

	if (complex)
		lightsSpecularColor += dirDetailedShadow * GrassLighting::GetLightSpecularInput(SharedData::DirLightDirection.xyz, viewDirection, normal, dirLightColor, SharedData::grassLightingSettings.Glossiness) * Color::VanillaNormalization();

#			if defined(LIGHT_LIMIT_FIX)
	uint clusterIndex = 0;
	uint lightCount = 0;

	if (LightLimitFix::GetClusterIndex(screenUV, viewPosition.z, clusterIndex)) {
		lightCount = LightLimitFix::lightGrid[clusterIndex].lightCount;
		if (lightCount) {
			uint lightOffset = LightLimitFix::lightGrid[clusterIndex].offset;

			[loop] for (uint i = 0; i < lightCount; i++)
			{
				uint clusteredLightIndex = LightLimitFix::lightList[lightOffset + i];
				LightLimitFix::Light light = LightLimitFix::lights[clusteredLightIndex];

				float3 lightDirection = light.positionWS.xyz - input.WorldPosition.xyz;
				float lightDist = length(lightDirection);

#				if defined(ISL)
				float intensityMultiplier = InverseSquareLighting::GetAttenuation(lightDist, light);
				if (intensityMultiplier < 1e-5)
					continue;
#				else
				float intensityFactor = saturate(lightDist / light.radius);
				if (intensityFactor == 1)
					continue;

				float intensityMultiplier = 1 - intensityFactor * intensityFactor;
#				endif

				float3 lightColor = Color::PointLight(light.color.xyz) * intensityMultiplier * light.fade;
				float lightShadow = 1.0;

				float shadowComponent = 1.0;
				if (light.lightFlags & LightLimitFix::LightFlags::Shadow) {
					shadowComponent = shadowColor[light.shadowLightIndex];
					lightShadow *= shadowComponent;
				}

				float3 normalizedLightDirection = normalize(lightDirection);

				lightColor *= lightShadow;

				float lightAngle = dot(normal, normalizedLightDirection);
				float lightNoL = dot(normalizedLightDirection.xyz, viewDirection);
				float3 lightDiffuseColor;

				lightDiffuseColor = lightColor * saturate(lightAngle);

				subsurfaceColor += lightColor * GetSoftLightMultiplier(lightAngle, softLightRolloff) * Color::VanillaNormalization();

				lightsDiffuseColor += lightDiffuseColor * Color::VanillaNormalization();

				if (complex)
					lightsSpecularColor += GrassLighting::GetLightSpecularInput(normalizedLightDirection, viewDirection, normal, lightColor, SharedData::grassLightingSettings.Glossiness) * Color::VanillaNormalization();
			}
		}
	}
#			endif  // LIGHT_LIMIT_FIX

	diffuseColor += lightsDiffuseColor;

	float3 directionalAmbientColor = Color::Ambient(max(0, SharedData::GetAmbient(normal)));

#				if defined(IBL)
	if (SharedData::iblSettings.EnableIBL)
		directionalAmbientColor = ImageBasedLighting::GetDiffuseIBL(directionalAmbientColor, -normal);
#				endif

	diffuseColor += directionalAmbientColor;
	diffuseColor += subsurfaceColor * albedo;
	diffuseColor *= albedo;

	directionalAmbientColor *= albedo;

#				if defined(SKYLIGHTING)
	Skylighting::ApplySkylighting(diffuseColor, directionalAmbientColor, albedo, skylightingDiffuse);
#				endif

	specularColor += lightsSpecularColor;
	specularColor *= specColor.w * SharedData::grassLightingSettings.SpecularStrength;

#			if defined(LIGHT_LIMIT_FIX) && defined(LLFDEBUG)
	if (SharedData::lightLimitFixSettings.EnableLightsVisualisation) {
		if (SharedData::lightLimitFixSettings.LightsVisualisationMode == 0) {
			diffuseColor.xyz = Color::TurboColormap(0);
		} else if (SharedData::lightLimitFixSettings.LightsVisualisationMode == 1) {
			diffuseColor.xyz = Color::TurboColormap(0);
		} else {
			diffuseColor.xyz = Color::TurboColormap((float)lightCount / MAX_CLUSTER_LIGHTS);
		}
	} else {
		psout.Diffuse = float4(diffuseColor, 1);
	}
#			else
	psout.Diffuse.xyz = diffuseColor;
#			endif

	float3 normalVS = normalize(FrameBuffer::WorldToView(normal, false));
	psout.Albedo = float4(albedo, 1);
	psout.NormalGlossiness = float4(GBuffer::EncodeNormal(normalVS), specColor.w, 1);

	psout.Specular = float4(specularColor, 1);
	psout.Masks = float4(0, 0, Color::RGBToYCoCg(directionalAmbientColor).x, 0);
	psout.Masks2 = float4(1.0 - vertexAO, 0, 0, 0);
#		endif
	return psout;
}
#	else
PS_OUTPUT main(PS_INPUT input)
{
	PS_OUTPUT psout;

#		if defined(SKYLIGHTING_SHADOW_VIS)
	float skylightingShadowVisibility = 1.0;
#		endif

	float4 baseColor = TexBaseSampler.SampleBias(SampBaseSampler, input.TexCoord.xy, SharedData::MipBias);

#		if defined(RENDER_DEPTH)
	float diffuseAlpha = input.Color.w * baseColor.w;
	if ((diffuseAlpha - AlphaTestRefRS) < 0) {
		discard;
	}
#		endif  // RENDER_DEPTH || DO_ALPHA_TEST

#		if defined(RENDER_DEPTH)
	// Depth
	psout.PS.xyz = input.Depth.xxx / input.Depth.yyy;
	psout.PS.w = diffuseAlpha;
#		else
	if (SharedData::lodBlendingSettings.DisableTerrainVertexColors)
		input.Color.xyz = 1;

	float3 viewPosition = mul(FrameBuffer::CameraView, float4(input.WorldPosition.xyz, 1)).xyz;
	float2 screenUV = FrameBuffer::ViewToUV(viewPosition);
	float screenNoise = Random::InterleavedGradientNoise(input.HPosition.xy, SharedData::FrameCount);

	float4 shadowColor = TexShadowMaskSampler.Load(int3(input.HPosition.xy, 0));

	float llDirLightMult = (SharedData::linearLightingSettings.enableLinearLighting && !SharedData::linearLightingSettings.isDirLightLinear) ? SharedData::linearLightingSettings.dirLightMult : 1.0f;
	float3 dirLightColor = Color::DirectionalLight(SharedData::DirLightColor.xyz / max(llDirLightMult, 1e-5), SharedData::linearLightingSettings.isDirLightLinear) * llDirLightMult;

	// Apply world shadow (terrain shadows, cloud shadows) directly to light color
	if (!SharedData::InInterior)
		dirLightColor *= ShadowSampling::GetWorldShadow(input.WorldPosition.xyz, FrameBuffer::CameraPosAdjust.xyz);

	float dirDetailedShadow = 1.0;

	if (!SharedData::InInterior)
		dirDetailedShadow = shadowColor.x;

#			if defined(SCREEN_SPACE_SHADOWS)
	if (!SharedData::InInterior)
		dirDetailedShadow *= ScreenSpaceShadows::GetScreenSpaceShadow(input.HPosition.xyz, screenUV, screenNoise);
#			endif  // SCREEN_SPACE_SHADOWS

	float3 diffuseColor = dirLightColor * dirDetailedShadow;

#			if defined(LIGHT_LIMIT_FIX)
	uint clusterIndex = 0;
	uint lightCount = 0;

	if (LightLimitFix::GetClusterIndex(screenUV, viewPosition.z, clusterIndex)) {
		lightCount = LightLimitFix::lightGrid[clusterIndex].lightCount;
		if (lightCount) {
			uint lightOffset = LightLimitFix::lightGrid[clusterIndex].offset;

			[loop] for (uint i = 0; i < lightCount; i++)
			{
				uint clusteredLightIndex = LightLimitFix::lightList[lightOffset + i];
				LightLimitFix::Light light = LightLimitFix::lights[clusteredLightIndex];

				float3 lightDirection = light.positionWS.xyz - input.WorldPosition.xyz;
				float lightDist = length(lightDirection);

#				if defined(ISL)
				float intensityMultiplier = InverseSquareLighting::GetAttenuation(lightDist, light);
				if (intensityMultiplier < 1e-5)
					continue;
#				else
				float intensityFactor = saturate(lightDist / light.radius);
				if (intensityFactor == 1)
					continue;

				float intensityMultiplier = 1 - intensityFactor * intensityFactor;
#				endif

				const bool isPointLightLinear = light.lightFlags & LightLimitFix::LightFlags::Linear;
				float3 lightColor = Color::PointLight(light.color.xyz, isPointLightLinear) * intensityMultiplier * light.fade;

				float lightShadow = 1.0;

				float shadowComponent = 1.0;
				if (light.lightFlags & LightLimitFix::LightFlags::Shadow) {
					shadowComponent = shadowColor[light.shadowLightIndex];
					lightShadow *= shadowComponent;
				}

				lightColor *= lightShadow;

				diffuseColor += lightColor;
			}
		}
	}
#			endif  // LIGHT_LIMIT_FIX

	float3 ddx = ddx_coarse(input.WorldPosition);
	float3 ddy = ddy_coarse(input.WorldPosition);
	float3 normal = -normalize(cross(ddx, ddy));

	float3 vertexColor = Color::ColorToLinear(input.Color.xyz);
	float vertexAO = max(max(vertexColor.r, vertexColor.g), vertexColor.b);
	vertexColor /= max(vertexAO, EPSILON_DIVISION);

#			if defined(SKYLIGHTING)
	float3 positionMSSkylight = input.WorldPosition.xyz;
	sh2 skylightingSH = Skylighting::Sample(positionMSSkylight, normal
#				if defined(SKYLIGHTING_SHADOW_VIS)
		, skylightingShadowVisibility
#				endif
	);
	float skylightingDiffuse = Skylighting::GetSkylightingDiffuse(skylightingSH, positionMSSkylight, normal, vertexAO);
#			endif  // SKYLIGHTING

	float3 directionalAmbientColor = Color::Ambient(max(0, SharedData::GetAmbient(normal)));

#			if defined(IBL)
	if (SharedData::iblSettings.EnableIBL)
		directionalAmbientColor = ImageBasedLighting::GetDiffuseIBL(directionalAmbientColor, -normal);
#			endif

	float3 albedo = baseColor.xyz * vertexColor;

	diffuseColor += directionalAmbientColor;

	diffuseColor *= albedo;
	directionalAmbientColor *= albedo;

#			if defined(SKYLIGHTING)
	Skylighting::ApplySkylighting(diffuseColor, directionalAmbientColor, albedo, skylightingDiffuse);
#			endif

	psout.Diffuse.xyz = diffuseColor;

	psout.Diffuse.w = 1;

	psout.MotionVectors = MotionBlur::GetSSMotionVector(input.WorldPosition, input.PreviousWorldPosition);
	psout.Normal.xy = GBuffer::EncodeNormal(FrameBuffer::WorldToView(normal, false));
	psout.Normal.zw = 0;

	psout.Albedo = float4(albedo, 1);
	psout.Masks = float4(0, 0, Color::RGBToYCoCg(directionalAmbientColor).x, 0);
	psout.Masks2 = float4(1.0 - vertexAO, 0, 0, 0);
#		endif

	return psout;
}
#	endif

#endif  // PSHADER
