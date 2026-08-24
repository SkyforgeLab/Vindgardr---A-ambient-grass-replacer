struct PS_INPUT
{
	float4 Position : SV_POSITION;
	float2 LocalUV : TEXCOORD0;
	float BrightnessMul : TEXCOORD1;
	float Alpha : TEXCOORD2;
	float Backlight : TEXCOORD3;
};

// Pale warm gold -- sunlit dust/pollen, distinct from Fireflies' warm yellow-green glow. HDR-bright
// so vanilla bloom picks it up on its own, same "just output a bright enough additive color"
// approach Fireflies'/Pine Needles' own glows already use -- no explicit bloom-buffer hookup exists
// in this codebase.
static const float3 GLOW_COLOR = float3(1.0, 0.92, 0.72);
// A base glow (present even unbacklit, since pollen should have some faint visible presence
// drifting through the air) plus an additive kick from the backlit glint term below.
static const float BASE_INTENSITY = 0.35;
static const float BACKLIGHT_INTENSITY = 2.2;

float4 main(PS_INPUT input)
	: SV_TARGET
{
	float alpha = input.Alpha;
	if (alpha <= 0.001)
		discard;

	// Soft radial falloff from the billboard's center, not a hard cutout -- same idiom
	// FireflyPS.hlsl already uses for its own glow.
	float dist = length(input.LocalUV);
	float radial = saturate(1.0 - dist);
	radial = radial * radial;
	if (radial <= 0.001)
		discard;

	float intensity = BASE_INTENSITY + input.Backlight * BACKLIGHT_INTENSITY;
	float3 color = GLOW_COLOR * intensity * radial * input.BrightnessMul;

	// Additive blend (see Pollen.cpp's blend state) -- alpha here only fades the brief spawn/death
	// transition in/out, the glow itself is pure addition on top of whatever's behind it.
	return float4(color, alpha);
}
