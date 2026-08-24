#pragma once

#include "Buffer.h"

/**
 * Ambient GPU particle feature: fine pollen drifting with the prevailing wind low over grass.
 *
 * The daytime complement to Fireflies (src/Features/Fireflies.h) -- built directly on that
 * feature's now-proven architecture: its own independent copy of the grass-anchor spawn cache
 * (RE::TES::GetLandTexture's textureGrassList, fern/shrub/ivy excluded, RE::TES::GetLandHeight for
 * real ground height, each candidate guarded by a `cellLand != nullptr` check before either call),
 * and the same live `ActiveCount`-style density slider. Deliberately a separate, self-contained
 * copy of that logic rather than sharing Fireflies' own buffer/cache -- cross-feature coupling on
 * a live GPU resource is exactly the kind of fragile dependency an earlier attempt this session
 * (reusing TerrainShadows' cached heightmap from a different feature) got burned by.
 *
 * Two real differences from Fireflies: motion is wind-driven (RE::TES::GetLandTexture-anchored
 * spawn, but WindField::SampleBend + a derived prevailing wind direction push it, using the same
 * saturate()-clamped-lerp-toward-a-target drag pattern Pine Needles' wind coupling stabilized on,
 * not the earlier force-based version that was unstable at Skyrim's world scale), and density is
 * continuous across day/night rather than a hard gate -- much denser during the day, but not fully
 * absent at night (see Settings::NightDensityFraction).
 *
 * Rendered procedurally (no sprite texture) for this first pass -- a soft radial glow billboard,
 * same idiom FireflyPS.hlsl already uses for its own glow. Real sprite art can be reconsidered
 * later, once this reads right; deliberately sidestepping the color-space/bloom/source-art-alpha
 * saga Pine Needles' real-sprite work took most of a session to work through.
 */
struct Pollen : Feature
{
public:
	virtual inline std::string GetName() override { return "Pollen"; }
	virtual std::string GetDisplayName() override { return T("feature.pollen.name", "Pollen"); }
	virtual inline std::string GetShortName() override { return "Pollen"; }
	virtual std::string_view GetCategory() const override { return FeatureCategories::kGrass; }

	virtual std::pair<std::string, std::vector<std::string>> GetFeatureSummary() override
	{
		return { T("feature.pollen.description", "Fine pollen drifting with the wind over real grass -- dense in daylight, sparser at night."),
			{ T("feature.pollen.key_feature_1", "Real grass-coverage spawn"),
				T("feature.pollen.key_feature_2", "Wind-driven drift, day/night density") } };
	};

	struct Settings
	{
		bool EnablePollen = 1;
		// Billboard half-size (world units) and final glow brightness multiplier -- live-adjustable
		// rather than baked shader constants, see PollenVS.hlsl/PollenPS.hlsl. Much smaller than
		// Fireflies' glow -- pollen should read as fine drifting dust, not glowing orbs.
		float GlowSize = 1.0f;
		float Brightness = 1.0f;
		// Radius (world units) around the player that RescanGrassAnchors searches for real grass --
		// same convention as Fireflies::Settings::SpawnRadius.
		float SpawnRadius = 6000.0f;
		// How many of the kNumParticles buffer slots are allowed to spawn at full (daytime)
		// density -- the actual count respawning at any moment is this scaled down by the
		// day/night factor, see NightDensityFraction below. Live-adjustable so density tuning
		// never needs a rebuild, same pattern Fireflies::Settings::ActiveFireflyCount uses.
		int32_t ActiveParticleCount = 3000;
		// Fraction of the daytime density that remains at full night (0 = old hard day-only gate,
		// 1 = constant density regardless of time). Pollen should still be present at night, just
		// noticeably sparser than during the day.
		float NightDensityFraction = 0.2f;
	};
	Settings settings;

	// Buffer capacity ceiling -- must match NUM_PARTICLES in PollenUpdateCS.hlsl exactly.
	static constexpr uint32_t kNumParticles = 4000;

	// Real grass-covered spawn locations, refreshed periodically by RescanGrassAnchors() (CPU
	// side, see Pollen.cpp) and uploaded to the GPU each frame -- independent copy of Fireflies'
	// own grassAnchors/grassAnchorBuffer, see the header comment on why this isn't shared state.
	struct GrassAnchor
	{
		RE::NiPoint3 position;
	};
	// Smaller than Fireflies' 512 -- pollen doesn't need to read as visible from a whole valley
	// away the way fireflies do, just densely present over nearby grass.
	static constexpr uint32_t kMaxGrassAnchors = 256;
	eastl::vector<GrassAnchor> grassAnchors;
	uint32_t nextGrassAnchorSlot = 0;

	// GPU-resident particle state -- StructuredBuffer element, must byte-match
	// PollenUpdateCS.hlsl's (and PollenVS.hlsl's) Particle struct exactly (no reflection, no
	// automatic padding). Unlike Fireflies (which only ever nudges a fixed spawnCenter with small
	// noise), pollen genuinely travels via a real position/velocity integrated against the wind --
	// see PollenUpdateCS.hlsl's alive branch.
	struct alignas(16) Particle
	{
		float3 position;
		float3 velocity;
		// Per-particle hash seed, rolled once at spawn -- drives the small perpendicular wander
		// noise layered on top of the wind drift so particles don't all trace identical paths.
		float seed;
		float age;
		float lifetime;
		// Per-particle peak-brightness variance, rolled once at spawn (~0.7-1.3).
		float brightnessScale;
		// Real ground height at the grass anchor this particle spawned near, plus a fixed hover
		// offset above it, baked together at spawn time (~10-40 units above ground -- pollen
		// should hover low, closer to the grass than Fireflies' higher glow). The alive branch's
		// wind integration gently spring-pulls vertical velocity back toward this height rather
		// than letting the particle drift arbitrarily far up or down over its lifetime.
		float hoverHeight;
		float pad0;
	};
	STATIC_ASSERT_ALIGNAS_16(Particle);

	// Must byte-match PollenUpdateCS.hlsl's Anchor struct exactly.
	struct alignas(16) GrassAnchorPacked
	{
		float3 position;
		float pad0;
	};
	STATIC_ASSERT_ALIGNAS_16(GrassAnchorPacked);

	struct alignas(16) PerFrame
	{
		float Time;
		float DeltaTime;
		// In-game hours elapsed -- drives the prevailing wind direction's discrete random changes,
		// same derivation PineNeedleUpdateCS.hlsl already uses (tied to game time, not real time,
		// and matching the same wind direction the grass/needles around the pollen are reacting to).
		float GameHoursPassed;
		// How many of the uploaded Anchors slots are actually valid this frame -- see
		// Fireflies.h's identical field for the full rationale.
		uint32_t AnchorCount;
		// Already scaled by the day/night factor in Pollen::UpdateParticles() (unlike Fireflies'
		// ActiveCount, which is the raw slider value) -- see Settings::NightDensityFraction.
		uint32_t ActiveCount;
		float pad0;
		float pad1;
		float pad2;
	};
	STATIC_ASSERT_ALIGNAS_16(PerFrame);

	// Billboard half-size + final brightness multiplier, uploaded from the matching
	// settings.GlowSize/Brightness fields each frame -- see PollenVS.hlsl.
	struct alignas(16) RenderParams
	{
		float Time;
		float GlowSize;
		float Brightness;
		float pad0;
	};
	STATIC_ASSERT_ALIGNAS_16(RenderParams);

	ConstantBuffer* perFrame = nullptr;
	ConstantBuffer* renderParams = nullptr;
	// RWStructuredBuffer<Particle>, GPU-only (D3D11_USAGE_DEFAULT): persists across frames, never
	// read back to or reinitialized from the CPU after creation.
	eastl::unique_ptr<Buffer> particleBuffer = nullptr;
	// Dynamic upload buffer (Map/Unmap WRITE_DISCARD each frame), same idiom as
	// Fireflies::grassAnchorBuffer.
	eastl::unique_ptr<Buffer> grassAnchorBuffer = nullptr;

	float accumulatedTime = 0.0f;

	/** @brief Creates the particle pool (zero-initialized) and the per-frame grass-anchor upload buffer. */
	virtual void SetupResources() override;

	/** @brief Draws the ImGui settings UI. */
	virtual void DrawSettings() override;

	virtual void LoadSettings(json& o_json) override;
	virtual void SaveSettings(json& o_json) override;
	virtual void RestoreDefaultSettings() override;

	/**
	 * @brief 1.0 during full day, smoothstep-eased to 0.0 across the same dusk/dawn window
	 * Fireflies::ComputeNightFactor() uses (they're complementary by construction -- both derive
	 * from the same RE::Sky/RE::TESClimate sunrise/sunset data).
	 */
	float ComputeDayFactor();

	/**
	 * @brief Tests a handful of random nearby points for real grass coverage and refreshes
	 * grassAnchors with the ones that qualify. Independent copy of
	 * Fireflies::RescanGrassAnchors() -- see this file's header comment on why it isn't shared.
	 */
	void RescanGrassAnchors();

	/** @brief Releases the cached particle-update compute shader and draw shaders so they can be recompiled. */
	virtual void ClearShaderCache() override;

	/** @brief Returns the particle-update compute shader, compiling it on first use. */
	ID3D11ComputeShader* GetPollenUpdateCS();
	ID3D11ComputeShader* pollenUpdateCS = nullptr;

	/** @brief Uploads the current grass-anchor list and dispatches the particle simulation. */
	void UpdateParticles();

	/** @brief Per-frame hook: TTL-gates RescanGrassAnchors(), always runs UpdateParticles(). */
	virtual void Prepass() override;

	// Cached shaders for the world-space draw call.
	ID3D11VertexShader* pollenVertexShader = nullptr;
	ID3D11PixelShader* pollenPixelShader = nullptr;
	ID3D11VertexShader* GetPollenVertexShader();
	ID3D11PixelShader* GetPollenPixelShader();
	// Additive, not alpha blend -- a glow should only ever brighten what's behind it.
	ID3D11BlendState* additiveBlendState = nullptr;
	ID3D11DepthStencilState* depthTestNoWriteState = nullptr;
	ID3D11RasterizerState* cullNoneRasterizerState = nullptr;

	/**
	 * @brief Draws every particle as a depth-tested, additively-blended glow billboard.
	 *
	 * Called once per frame from Deferred::DeferredPasses(), same injection point as
	 * Fireflies::Draw()/PineNeedles::Draw(). Binds the real scene depth buffer (kMAIN) for
	 * occlusion, saves and restores the small slice of pipeline state it touches.
	 */
	void Draw();
};
