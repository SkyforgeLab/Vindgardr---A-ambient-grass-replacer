#include "Common/Math.hlsli"
#include "Common/SharedData.hlsli"

struct PS_INPUT
{
	float4 Position : SV_POSITION;
	float2 LocalUV : TEXCOORD0;
	float FlashPhase : TEXCOORD1;
	float BrightnessMul : TEXCOORD2;
	float Alpha : TEXCOORD3;
};

// Warm yellow-green, the classic firefly/lightning-bug color -- HDR-bright so vanilla bloom picks
// it up on its own (same "just output a bright enough additive color" approach Pine Needles'
// backlit glow already uses, see PineNeedlePS.hlsl -- no explicit bloom-buffer hookup exists in
// this codebase).
static const float3 GLOW_COLOR = float3(0.75, 1.0, 0.35);
static const float GLOW_INTENSITY = 2.4;

// How much brighter the glow reads as the ambient scene gets darker -- a firefly should pop more
// against a black forest floor than a moonlit clearing. Not physically exact exposure
// compensation, just a cheap multiplier driven by the real light's own brightness (SharedData::
// DirLightColor -- dim/near-zero at night, bright in daylight, which combined with NightFactor
// already gating spawning means this mostly just adds a bit of extra pop deep in shadow).
static const float DARKNESS_BOOST_MAX = 1.6;

// Short bright pulse with a much longer dark gap -- a plain continuous sine reads as a smooth
// breathing glow, not a firefly's characteristic on/off flash. Compressing the bright part of the
// cycle into a small fraction of the period via this K factor is what gets the "blink" character.
float FlashPulse(float phase)
{
	static const float K = 6.0;
	return saturate(sin(phase * Math::TAU) * K - (K - 1.0));
}

float4 main(PS_INPUT input)
	: SV_TARGET
{
	float alpha = input.Alpha;
	if (alpha <= 0.001)
		discard;

	// Soft radial falloff from the billboard's center, not a hard cutout -- a glow should fade,
	// not have a visible disc edge.
	float dist = length(input.LocalUV);
	float radial = saturate(1.0 - dist);
	radial = radial * radial;
	if (radial <= 0.001)
		discard;

	float flash = FlashPulse(input.FlashPhase);

	float dirLightLuma = dot(SharedData::DirLightColor.rgb, float3(0.299, 0.587, 0.114));
	float darknessBoost = lerp(DARKNESS_BOOST_MAX, 1.0, saturate(dirLightLuma));

	float3 color = GLOW_COLOR * GLOW_INTENSITY * radial * flash * input.BrightnessMul * darknessBoost;

	// Additive blend (see Fireflies.cpp's blend state) -- alpha here only fades the brief
	// spawn/death transition in/out, the glow itself is pure addition on top of whatever's behind
	// it.
	return float4(color, alpha);
}
