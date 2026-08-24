namespace WindField
{
	// Low 16 bits = simulated bend (0 = resting upright, 1 = fully bent downwind, packed as
	// f16), high 16 bits = bend velocity (f16) -- see WindFieldUpdateCS.hlsl for why it's packed
	// into a single R32_UINT texel instead of a two-channel float texture.
	Texture2D<uint> Field : register(t101);

	// Ring-down envelope of |bend velocity| -- see WindFieldUpdateCS.hlsl for why tip flutter
	// should be driven by this instead of raw velocity.
	Texture2D<float> FlutterEnergy : register(t102);

	// One array slice per chain node -- see WindFieldUpdateCS.hlsl's CHAIN_SEGMENTS comment for
	// why a real connected chain replaces the old single-bend arc formula.
	Texture2DArray<uint2> ChainField : register(t103);
	static const uint CHAIN_SEGMENTS = 12;
	static const float CHAIN_APPROX_BLADE_HEIGHT = 70.0;  // must match WindFieldUpdateCS.hlsl

	cbuffer WindFieldPerFrame : register(b6)
	{
		float Time;
		float DeltaTime;
		// In-game hours elapsed (RE::Calendar::GetHoursPassed()) -- drives the prevailing wind
		// direction's discrete random changes, tied to game time rather than real time.
		float GameHoursPassed;
		float pad0;
	}

	const static uint TEXTURE_SIZE = 128;
	const static float WORLD_SIZE = 8192.0;

	// Wraps a texel index into [0, TEXTURE_SIZE) -- HLSL's % on a negative int returns a negative
	// result (unlike a true modulo), so this needs to be explicit rather than a plain %.
	int WrapTexel(int v)
	{
		return (v % (int)TEXTURE_SIZE + (int)TEXTURE_SIZE) % (int)TEXTURE_SIZE;
	}

	float DecodeBend(uint packed)
	{
		return f16tof32(packed & 0xFFFFu);
	}

	/**
	 * @brief Returns the current spring-simulated bend amount (roughly 0..1; may dip slightly
	 * negative right after a gust passes, as the blade's own elastic return briefly overshoots
	 * rest) for a world XY position.
	 *
	 * Manually bilinear-filtered across the 4 nearest texels: each texel covers 64 world units
	 * (WORLD_SIZE/TEXTURE_SIZE), comparable to a whole tuft's own footprint, so a plain nearest-
	 * texel Load() made blades within one tuft that happened to straddle a texel boundary --
	 * common once wind sampling switched to each blade's own true position instead of one shared
	 * point per tuft -- pop between sharply different bend values from their immediate neighbors,
	 * visible as jagged, torn-looking blade clusters. Can't use hardware bilinear sampling here:
	 * Field is a packed uint (bend + velocity in one texel), and interpolating the raw bit pattern
	 * between two texels is meaningless -- each value has to be unpacked to a float first.
	 */
	float SampleBend(float2 worldPositionXY)
	{
		float2 uv = frac(worldPositionXY / WORLD_SIZE) * TEXTURE_SIZE - 0.5;
		int2 texel0 = int2(floor(uv));
		float2 t = uv - floor(uv);

		float b00 = DecodeBend(Field.Load(int3(WrapTexel(texel0.x), WrapTexel(texel0.y), 0)));
		float b10 = DecodeBend(Field.Load(int3(WrapTexel(texel0.x + 1), WrapTexel(texel0.y), 0)));
		float b01 = DecodeBend(Field.Load(int3(WrapTexel(texel0.x), WrapTexel(texel0.y + 1), 0)));
		float b11 = DecodeBend(Field.Load(int3(WrapTexel(texel0.x + 1), WrapTexel(texel0.y + 1), 0)));

		return lerp(lerp(b00, b10, t.x), lerp(b01, b11, t.x), t.y);
	}

	/**
	 * @brief Returns the current tip-flutter drive strength for a world XY position (see
	 * WindFieldUpdateCS.hlsl). Manually bilinear-filtered for the same reason as SampleBend above
	 * (FlutterEnergy isn't packed, but kept consistent rather than mixing a hardware-sampled and a
	 * manually-filtered field).
	 */
	float SampleFlutterEnergy(float2 worldPositionXY)
	{
		float2 uv = frac(worldPositionXY / WORLD_SIZE) * TEXTURE_SIZE - 0.5;
		int2 texel0 = int2(floor(uv));
		float2 t = uv - floor(uv);

		float f00 = FlutterEnergy.Load(int3(WrapTexel(texel0.x), WrapTexel(texel0.y), 0));
		float f10 = FlutterEnergy.Load(int3(WrapTexel(texel0.x + 1), WrapTexel(texel0.y), 0));
		float f01 = FlutterEnergy.Load(int3(WrapTexel(texel0.x), WrapTexel(texel0.y + 1), 0));
		float f11 = FlutterEnergy.Load(int3(WrapTexel(texel0.x + 1), WrapTexel(texel0.y + 1), 0));

		return lerp(lerp(f00, f10, t.x), lerp(f01, f11, t.x), t.y);
	}

	float2 DecodeChainNode(uint2 packed)
	{
		return float2(f16tof32(packed.x & 0xFFFFu), f16tof32(packed.y & 0xFFFFu));
	}

	// Bilinear (world XY) sample of one chain array slice -- same 4-texel manual filter as
	// SampleBend above, and for the same reason (packed data, plus this is now genuinely a
	// different physical position per nearby blade, not just a shared scalar).
	float2 SampleChainNode(float2 worldPositionXY, uint segIndex)
	{
		float2 uv = frac(worldPositionXY / WORLD_SIZE) * TEXTURE_SIZE - 0.5;
		int2 texel0 = int2(floor(uv));
		float2 t = uv - floor(uv);

		float2 p00 = DecodeChainNode(ChainField.Load(int4(WrapTexel(texel0.x), WrapTexel(texel0.y), segIndex, 0)));
		float2 p10 = DecodeChainNode(ChainField.Load(int4(WrapTexel(texel0.x + 1), WrapTexel(texel0.y), segIndex, 0)));
		float2 p01 = DecodeChainNode(ChainField.Load(int4(WrapTexel(texel0.x), WrapTexel(texel0.y + 1), segIndex, 0)));
		float2 p11 = DecodeChainNode(ChainField.Load(int4(WrapTexel(texel0.x + 1), WrapTexel(texel0.y + 1), segIndex, 0)));

		return lerp(lerp(p00, p10, t.x), lerp(p01, p11, t.x), t.y);
	}

	/**
	 * @brief Returns this blade's actual chain position (x = displacement along the wind axis,
	 * y = height above the root) at height fraction heightT (0 = root, 1 = tip), linearly
	 * blending between the two nearest simulated chain nodes. This is a genuine sampled physical
	 * shape, not a formula evaluated from one shared angle -- the S-curve a real blade shows while
	 * a gust is still propagating up it comes directly from the chain simulation itself.
	 */
	float2 SampleChainPosition(float2 worldPositionXY, float heightT)
	{
		float chainT = saturate(heightT) * CHAIN_SEGMENTS;
		uint seg0 = (uint)floor(chainT);
		uint seg1 = min(seg0 + 1, CHAIN_SEGMENTS);
		float segBlend = chainT - seg0;

		float2 pos0 = (seg0 == 0) ? float2(0.0, 0.0) : SampleChainNode(worldPositionXY, seg0 - 1);
		float2 pos1 = (seg1 == 0) ? float2(0.0, 0.0) : SampleChainNode(worldPositionXY, seg1 - 1);
		return lerp(pos0, pos1, segBlend);
	}
}
