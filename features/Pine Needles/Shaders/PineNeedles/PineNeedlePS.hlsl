struct PS_INPUT
{
	float4 Position : SV_POSITION;
	float2 AtlasUV : TEXCOORD0;
	float Light : TEXCOORD2;
	float Alpha : TEXCOORD3;
	float Backlight : TEXCOORD4;
};

// Real needle sprite art (4 hand-authored variants, laid out as quadrants of one shared 2x2 atlas
// -- see PineNeedles.h's needleTextureArraySrv / LoadNeedleTextures) -- replaces the earlier
// flat-color procedural diamond. A plain Texture2D atlas rather than a Texture2DArray: that's a
// far more common D3D11 resource/mip-gen combination, matching Util::IconLoader.cpp's own proven
// PNG+auto-mip loading pattern for UI icons.
Texture2D NeedleTexture : register(t0);
SamplerState NeedleSampler : register(s0);

// Must byte-match PineNeedles.h's PSParams struct exactly -- live-adjustable (Settings UI) rather
// than baked shader constants. These were baked constants through several rounds of tuning, which
// meant every adjustment needed a full rebuild + game restart to see -- promoted to a cbuffer so
// they can be dragged live in-game instead, the same way VSParams' HalfLength/HalfWidth already are.
cbuffer PerFrameCB : register(b0)
{
	// Remaps the source alpha into a cutout: 0 at AlphaLow and below, fully opaque at AlphaHigh and
	// above, linear in between. Lower AlphaHigh to harden a still-too-translucent edge further.
	float AlphaLow;
	float AlphaHigh;
	// Multiplies color on the shaded (edge-on-to-light) side; 1.0 = no darkening at all.
	float LightFloor;
	// Strength of the additive warm backlit glow below -- 0 = off.
	float BacklightIntensity;
}

// Warm gold/amber the needle glows toward when backlit (see PineNeedleVS.hlsl's Backlight) -- a
// real sunlit dust mote/thin organic sliver skews warm and bright when lit from behind, not the
// needle's own dry surface color.
static const float3 BACKLIT_GLOW_COLOR = float3(1.0, 0.82, 0.5);

float4 main(PS_INPUT input)
	: SV_TARGET
{
	// SampleLevel(...,0) forces mip 0 rather than letting the sampler pick a coarser mip. Each
	// sprite's needle is a thin diagonal stroke on an otherwise-transparent 128x128 canvas, and
	// D3D11's auto-generated mips are a naive box filter with no coverage preservation -- at any
	// higher mip, the opaque stroke's alpha gets averaged down toward the surrounding
	// transparency almost everywhere, so on a quad this small the sampler was picking a mip whose
	// alpha never clears the discard threshold, making needles invisible entirely rather than just
	// soft/aliased. Always sampling mip 0 trades a little aliasing at long distance for the needle
	// actually being visible at all.
	float4 tex = NeedleTexture.SampleLevel(NeedleSampler, input.AtlasUV, 0);

	float hardAlpha = saturate((tex.a - AlphaLow) / max(AlphaHigh - AlphaLow, 1e-4));

	// Hard cutout via discard (not a soft alpha-blended edge) -- same "solid sliver, not
	// half-transparent" intent the old procedural taper had.
	if (hardAlpha < 0.05)
		discard;

	float alpha = hardAlpha * input.Alpha;
	if (alpha <= 0.001)
		discard;

	// Lighting-based darkening -- LightFloor 1.0 disables it entirely (lerp(1,1,x) is always 1).
	float3 color = tex.rgb * lerp(LightFloor, 1.0, input.Light);

	// Backlit glow: not physically accurate (a real needle doesn't emit more light than hits it),
	// but this is the standard "dust mote in a sunbeam" cheat that keeps small debris readable
	// against dark, busy backgrounds -- additive, so it only ever brightens, on top of whatever
	// the base shading already produced.
	color += BACKLIT_GLOW_COLOR * input.Backlight * BacklightIntensity;

	return float4(color, alpha);
}
