#pragma once

#include "Buffer.h"

/**
 * Ambient GPU particle feature: fireflies that wander over grass at night.
 *
 * Gated on exterior cells, `NightFactor` (derived from the same sunrise/sunset timing SkySync
 * already computes from, see Fireflies.cpp) above zero, AND real grass coverage:
 * RescanGrassAnchors() periodically tests random nearby points via RE::TES::GetLandTexture's
 * textureGrassList (does this ground texture actually spawn grass, excluding fern/shrub clutter?)
 * and RE::TES::GetLandHeight (real terrain elevation there), keeping a rolling cache of qualifying
 * points (grassAnchors) that the GPU spawns particles from -- same "CPU discovers candidates, GPU
 * picks from an uploaded list" architecture PineNeedles uses for its tree emitters. Height comes
 * from the anchor's own real terrain height, not the player's -- this is what makes fireflies
 * visible at the correct low elevation even when looking down into a distant valley from a
 * hilltop, instead of floating at the player's own (much higher) elevation.
 *
 * This exact mechanism was tried once already this session and reverted after a run of game
 * crashes that seemed to track it -- but the actual crash cause turned out to be unrelated to
 * this code entirely (confirmed directly by the user after independently tracking it down on
 * their own system). Reinstated on that basis, carrying forward the one real lesson from that
 * round: guard every RE::TES::GetLandTexture/GetLandHeight call with a `cellLand != nullptr`
 * check first (not TESObjectCELL::IsAttached(), which turned out to be far too restrictive and
 * silently starved the whole anchor cache to zero) so a candidate position outside currently-
 * loaded land data can never reach these calls.
 *
 * Movement is pure per-particle noise-driven wander (position computed directly from a
 * persistent seed + time in the vertex shader), not force integration -- real firefly flight
 * reads as self-directed meandering, not blown debris, and this sidesteps the whole class of
 * drag-integration instability Pine Needles had to work through.
 */
struct Fireflies : Feature
{
public:
	virtual inline std::string GetName() override { return "Fireflies"; }
	virtual std::string GetDisplayName() override { return T("feature.fireflies.name", "Fireflies"); }
	virtual inline std::string GetShortName() override { return "Fireflies"; }
	virtual std::string_view GetCategory() const override { return FeatureCategories::kGrass; }

	virtual std::pair<std::string, std::vector<std::string>> GetFeatureSummary() override
	{
		return { T("feature.fireflies.description", "Ambient fireflies that wander over real grass at night, fading out at dawn and indoors."),
			{ T("feature.fireflies.key_feature_1", "Night-gated, real grass-coverage spawn"),
				T("feature.fireflies.key_feature_2", "Noise-driven wander, no wind coupling") } };
	};

	struct Settings
	{
		bool EnableFireflies = 1;
		// Billboard half-size (world units) and final glow brightness multiplier -- live-adjustable
		// rather than baked shader constants, see FireflyVS.hlsl/FireflyPS.hlsl.
		float GlowSize = 3.0f;
		float Brightness = 1.0f;
		// Radius (world units) around the player that RescanGrassAnchors searches for real grass --
		// roughly matches Skyrim's own default grass fade distance (fGrassStartFadeDistance ~7000)
		// so fireflies stay within the range grass itself is actually rendered, including distant
		// treelines/valleys visible from a hilltop.
		float SpawnRadius = 6000.0f;
		// How many of the kNumParticles buffer slots are actually allowed to spawn -- the buffer
		// itself is sized to a generous ceiling (see kNumParticles) so this can be dragged up live
		// in-game without a rebuild, instead of the ceiling itself needing to be raised (and the
		// game restarted) every time "more fireflies" comes up again.
		int32_t ActiveFireflyCount = 5000;
	};
	Settings settings;

	// Buffer capacity ceiling -- must match NUM_PARTICLES in FireflyUpdateCS.hlsl exactly.
	// settings.ActiveFireflyCount (live-adjustable, see above) controls how many of these slots
	// actually spawn.
	static constexpr uint32_t kNumParticles = 8000;

	// Real grass-covered spawn locations, refreshed periodically by RescanGrassAnchors() (CPU
	// side, see Fireflies.cpp) and uploaded to the GPU each frame -- same "CPU discovers, GPU
	// picks from an uploaded list" pattern PineNeedles::emitters/emitterBuffer already uses for
	// tree emitters.
	struct GrassAnchor
	{
		RE::NiPoint3 position;
	};
	// Raised from an earlier 128/256 alongside kNumParticles' own increase to 8000 -- more anchors
	// means more, smaller swarms spread more evenly across the visible area instead of a few dense
	// clumps with big empty gaps of grass between them.
	static constexpr uint32_t kMaxGrassAnchors = 512;
	// Fixed-size ring buffer -- round-robin overwrite as new candidates are found, so stale
	// anchors (e.g. after fast travel) simply age out over a few refresh cycles instead of
	// needing explicit distance-based pruning.
	eastl::vector<GrassAnchor> grassAnchors;
	uint32_t nextGrassAnchorSlot = 0;

	// GPU-resident particle state -- StructuredBuffer element, must byte-match
	// FireflyUpdateCS.hlsl's (and FireflyVS.hlsl's) Particle struct exactly (no reflection, no
	// automatic padding). No stored velocity/position: position is computed fresh each frame in
	// the vertex shader as spawnCenter + a wander offset derived from seed/age -- see FireflyVS.hlsl.
	struct alignas(16) Particle
	{
		// Wander anchor point. .xy drifts frame to frame (see FireflyUpdateCS.hlsl); .z is the
		// REAL ground height at the point this particle spawned (from RE::TES::GetLandHeight via
		// the grassAnchors cache, baked in once at spawn and held for the particle's lifetime --
		// not re-sampled every frame; a firefly drifting ~12 units/s over a 35-90s lifetime can
		// travel up to ~1000 units, so terrain height could drift slightly stale over a long life,
		// an accepted tradeoff rather than a per-frame terrain re-query).
		float3 spawnCenter;
		// Per-particle hash seed, rolled once at spawn -- drives wander phase and flash timing so
		// particles don't move or flash in lockstep.
		float seed;
		float age;
		float lifetime;
		// Per-particle peak-brightness variance, rolled once at spawn (~0.7-1.3).
		float brightnessScale;
		// Fixed hover height above spawnCenter.z (real ground), rolled once at spawn (~20-90
		// units).
		float heightOffset;
	};
	STATIC_ASSERT_ALIGNAS_16(Particle);

	// Must byte-match FireflyUpdateCS.hlsl's Anchor struct exactly.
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
		// 0..1, smoothstep-eased across the dusk/dawn window -- see Fireflies.cpp's
		// ComputeNightFactor(). 0 means "don't spawn, let existing particles finish their current
		// life and go dormant" rather than an abrupt pop.
		float NightFactor;
		// How many of the uploaded grassAnchors slots are actually valid this frame -- not the
		// buffer size (kMaxGrassAnchors), same "count separate from fixed buffer size" pattern
		// PineNeedles::PerFrame::EmitterCount already uses. 0 means "no known grass nearby yet"
		// (e.g. the first few seconds after loading, or genuinely grass-free surroundings like a
		// city) -- particles simply stay dormant rather than spawning anywhere.
		uint32_t AnchorCount;
		// How many of the kNumParticles buffer slots FireflyUpdateCS.hlsl is allowed to respawn --
		// see Settings::ActiveFireflyCount. Indices at or beyond this stay permanently dormant.
		uint32_t ActiveCount;
		float pad0;
		float pad1;
		float pad2;
	};
	STATIC_ASSERT_ALIGNAS_16(PerFrame);

	// Billboard half-size + final brightness multiplier, uploaded from the matching
	// settings.GlowSize/Brightness fields each frame -- see FireflyVS.hlsl. Live-adjustable
	// instead of baked shader constants.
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
	// read back to or reinitialized from the CPU after creation. Same idiom as
	// PineNeedles::particleBuffer.
	eastl::unique_ptr<Buffer> particleBuffer = nullptr;
	// Dynamic upload buffer (Map/Unmap WRITE_DISCARD each frame), same idiom as
	// PineNeedles::emitterBuffer -- uploads grassAnchors every frame regardless of whether
	// RescanGrassAnchors() found anything new that frame (the sim itself still needs to run every
	// frame even when the anchor list hasn't changed).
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
	 * @brief Replicates SkySync's own sunrise/sunset timing math (that field is private to
	 * SkySync, so this derives it independently from the same RE::Sky/RE::TESClimate data) into a
	 * continuous 0..1 factor, smoothstep-eased across a dusk/dawn window rather than a hard cutout,
	 * so spawning/fading isn't a visible pop.
	 */
	float ComputeNightFactor();

	/**
	 * @brief Tests a handful of random nearby points for real grass coverage and refreshes
	 * grassAnchors with the ones that qualify.
	 *
	 * TTL-gated in Prepass() (not called every frame), modeled directly on
	 * PineNeedles::RescanEmitters(): RE::TES::GetLandTexture's textureGrassList tells us whether a
	 * point has grass (excluding fern/shrub clutter, see Fireflies.cpp's HasNonFernGrass),
	 * RE::TES::GetLandHeight gives its real ground height. Both are cheap CPU-side engine calls,
	 * fine to call a handful of times per refresh, guarded by a cellLand-loaded check first.
	 */
	void RescanGrassAnchors();

	/** @brief Releases the cached particle-update compute shader and draw shaders so they can be recompiled. */
	virtual void ClearShaderCache() override;

	/** @brief Returns the particle-update compute shader, compiling it on first use. */
	ID3D11ComputeShader* GetFireflyUpdateCS();
	ID3D11ComputeShader* fireflyUpdateCS = nullptr;

	/** @brief Uploads the current grass-anchor list and dispatches the particle simulation. */
	void UpdateParticles();

	/** @brief Per-frame hook: TTL-gates RescanGrassAnchors(), always runs UpdateParticles(). */
	virtual void Prepass() override;

	// Cached shaders for the world-space draw call.
	ID3D11VertexShader* fireflyVertexShader = nullptr;
	ID3D11PixelShader* fireflyPixelShader = nullptr;
	ID3D11VertexShader* GetFireflyVertexShader();
	ID3D11PixelShader* GetFireflyPixelShader();
	// Additive, not alpha blend (unlike Pine Needles) -- a glow should only ever brighten what's
	// behind it, never occlude.
	ID3D11BlendState* additiveBlendState = nullptr;
	ID3D11DepthStencilState* depthTestNoWriteState = nullptr;
	ID3D11RasterizerState* cullNoneRasterizerState = nullptr;

	/**
	 * @brief Draws every particle as a depth-tested, additively-blended glow billboard.
	 *
	 * Called once per frame from Deferred::DeferredPasses(), same injection point as
	 * PineNeedles::Draw() (right after opaque geometry and blended decals, before
	 * water/transparency). Binds the real scene depth buffer (kMAIN) for occlusion, saves and
	 * restores the small slice of pipeline state it touches.
	 */
	void Draw();
};
