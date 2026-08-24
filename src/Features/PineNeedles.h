#pragma once

#include "Buffer.h"

/**
 * Prototype feature: tree-bound, wind-driven pine needle particles.
 *
 * Wind-blown pine needle particles must never read as a global weather effect -- needles
 * blowing through a city or a treeless mountaintop would immediately break immersion. So the
 * whole system is emitter-first: RescanEmitters() finds actual nearby pine trees, and every
 * particle spawns from one of them (see PineNeedleUpdateCS.hlsl) rather than from a global
 * field -- no pine trees nearby means no particles, by construction.
 *
 * Rendered as a world-oriented tumbling diamond silhouette (PineNeedleVS.hlsl), built per-frame
 * from each particle's own basisU/basisV rather than a camera-facing billboard, driven by a
 * pressure-force aerodynamics model in PineNeedleUpdateCS.hlsl.
 */
struct PineNeedles : Feature
{
public:
	virtual inline std::string GetName() override { return "Pine Needles"; }
	virtual std::string GetDisplayName() override { return T("feature.pine_needles.name", "Pine Needles"); }
	virtual inline std::string GetShortName() override { return "PineNeedles"; }
	virtual std::string_view GetCategory() const override { return FeatureCategories::kGrass; }

	virtual std::pair<std::string, std::vector<std::string>> GetFeatureSummary() override
	{
		return { T("feature.pine_needles.description", "Prototype: locates nearby pine trees so wind-blown needle particles can later be emitted only where pine trees actually stand, never as a global weather effect."),
			{ T("feature.pine_needles.key_feature_1", "Tree-bound emitter discovery") } };
	};

	struct Settings
	{
		bool EnablePineNeedles = 1;
		// Needle quad half-length/half-width (world units, before per-particle p.scale) -- see
		// PineNeedleVS.hlsl. Live-adjustable rather than baked shader constants so size can be
		// tuned in-game without a shader recompile.
		float NeedleHalfLength = 4.0f;
		// Raised from an earlier 0.3 -- that was tuned for the old procedural diamond (100% opaque
		// fill within its silhouette); the real sprite art's soft-edged brush stroke needs more
		// on-screen real estate to read clearly at the same width.
		float NeedleHalfWidth = 0.6f;
		// 0 = fully opaque (default -- needles are a hard silhouette cutout, see PineNeedlePS.hlsl),
		// 1 = fully transparent. Live-adjustable alpha multiplier, not the earlier soft-edge
		// blending bug that made needles read as half-transparent by default.
		float NeedleTransparency = 0.0f;

		// Live-adjustable versions of what were previously baked PineNeedlePS.hlsl constants --
		// promoted to settings after several rounds of "change a number, rebuild, redeploy, restart
		// the game, look again" turned out to be a much slower way to tune this than just letting
		// it be dragged live in-game, the same way NeedleHalfWidth/HalfLength already are.
		//
		// AlphaLow/AlphaHigh remap the sprite's own (soft, antialiased) alpha channel into a harder
		// cutout: source alpha at or below AlphaLow becomes fully transparent, at or above AlphaHigh
		// becomes fully opaque, linear in between. Still leaves a visible soft/translucent edge
		// where the source alpha sits inside that band -- lower AlphaHigh to harden the cutout
		// further if that edge is still reading as too transparent.
		float NeedleAlphaLow = 0.0f;
		float NeedleAlphaHigh = 0.10f;
		// Multiplies the sprite's own color on its shaded (edge-on-to-light) side; 1.0 = lighting
		// has no darkening effect at all.
		float NeedleLightFloor = 1.0f;
		// Strength of the additive warm backlit glow (see PineNeedleVS.hlsl's Backlight) -- 0 =
		// off. Earlier found to wash the needle's real color out toward pale grey/tan even at
		// fairly low values once combined with bloom on a thin quad, so left off by default.
		float NeedleBacklightIntensity = 0.0f;
	};
	Settings settings;

	struct Emitter
	{
		RE::NiPoint3 position;
		float sqDistance;
	};
	// Most recently discovered nearby pine tree positions. Rescanned periodically from Prepass
	// (see RescanEmitters) rather than every frame; uploaded to the GPU each frame in
	// UpdateParticles() regardless, since the particle sim itself still needs to run every frame
	// even when the emitter list hasn't changed.
	eastl::vector<Emitter> emitters;

	// Must match NUM_PARTICLES / MAX_EMITTERS in PineNeedleUpdateCS.hlsl exactly.
	static constexpr uint32_t kNumParticles = 2000;
	static constexpr uint32_t kMaxEmitters = 48;

	// GPU-resident particle state -- StructuredBuffer element, must byte-match
	// PineNeedleUpdateCS.hlsl's (and PineNeedleVS.hlsl's) Particle struct exactly (no reflection,
	// no automatic padding).
	struct alignas(16) Particle
	{
		float3 position;
		float3 velocity;
		// Needle orientation: basisU is the long (needle) axis, basisV the width axis -- together
		// they define the needle's actual silhouette in world space (not a camera-facing
		// billboard). The third axis (surface normal, used for the pressure force below) is
		// derived on the fly as cross(basisU, basisV) rather than stored, since consistently
		// rotating both stored axes by the same transform each step keeps them orthonormal.
		float3 basisU;
		float3 basisV;
		// Rotation axis for this step's tumble, itself slowly random-walking (see
		// PineNeedleUpdateCS.hlsl) rather than fixed -- a needle that only ever spun around one
		// axis would read as mechanical. Kept as explicit state (not re-derived) so the tumble
		// axis persists smoothly across frames instead of jittering.
		float3 rotAxis;
		float age;
		float lifetime;
		// Angular velocity (radians/sec) driving this frame's rotation about rotAxis. Coupled to
		// how face-on the needle sits to the relative wind (a real needle catches more torque
		// edge-first than face-first) plus a turbulence term -- see PineNeedleUpdateCS.hlsl.
		float omega;
		uint32_t emitterIndex;
		// Per-particle size multiplier (also doubles as a mass proxy: bigger/heavier needles are
		// less wind-responsive and fall faster -- see PineNeedleUpdateCS.hlsl's wind/gravity
		// coupling). Rolled once at spawn, ~0.6-1.4.
		float scale;
		// 0 = airborne (normal flight), 1 = stuck, 2 = wandering, 3 = hopping -- rolled once when
		// a particle first reaches ground level (see PineNeedleUpdateCS.hlsl's grounded branch).
		// Kept as a float (not an enum/uint) purely so it packs the same tightly-sequential way
		// as every other scalar field here; only ever compared against small integer values.
		float groundState;
		// Which of the 4 real needle sprite variants (quadrants of a shared 2x2 atlas texture, see
		// needleTextureArraySrv) this particle renders with, rolled once at spawn -- see
		// PineNeedleUpdateCS.hlsl/PineNeedleVS.hlsl. Repurposed from a previously-unused pad float
		// (same byte slot, no struct-size change).
		float textureVariant;
		float pad1;
		float pad2;
	};
	STATIC_ASSERT_ALIGNAS_16(Particle);

	// GPU-resident emitter list, uploaded from `emitters` each frame. A fixed-size buffer
	// (kMaxEmitters slots) rather than one sized to the live count, so PerFrame::EmitterCount --
	// not buffer size -- is what tells the compute shader how many entries are actually valid.
	struct alignas(16) EmitterPacked
	{
		float3 position;
		float radius;
	};
	STATIC_ASSERT_ALIGNAS_16(EmitterPacked);

	struct alignas(16) PerFrame
	{
		float Time;
		float DeltaTime;
		float GameHoursPassed;
		uint32_t EmitterCount;
	};
	STATIC_ASSERT_ALIGNAS_16(PerFrame);

	// Needle quad half-length/half-width/transparency, uploaded from the matching settings.Needle*
	// fields each frame -- see PineNeedleVS.hlsl. Live-adjustable instead of baked shader constants.
	struct alignas(16) VSParams
	{
		float HalfLength;
		float HalfWidth;
		float Transparency;
		float pad0;
	};
	STATIC_ASSERT_ALIGNAS_16(VSParams);

	// Live-adjustable versions of PineNeedlePS.hlsl's alpha-cutout/shading/backlight constants --
	// see Settings::NeedleAlphaLow etc. above for why these are settings now, not baked constants.
	struct alignas(16) PSParams
	{
		float AlphaLow;
		float AlphaHigh;
		float LightFloor;
		float BacklightIntensity;
	};
	STATIC_ASSERT_ALIGNAS_16(PSParams);

	ConstantBuffer* perFrame = nullptr;
	ConstantBuffer* vsParams = nullptr;
	ConstantBuffer* psParams = nullptr;
	// RWStructuredBuffer<Particle>, GPU-only (D3D11_USAGE_DEFAULT): persists across frames, never
	// read back to or reinitialized from the CPU after creation.
	eastl::unique_ptr<Buffer> particleBuffer = nullptr;
	// Dynamic upload buffer (Map/Unmap WRITE_DISCARD each frame), same idiom as
	// GrassCollision::collisionInstances.
	eastl::unique_ptr<Buffer> emitterBuffer = nullptr;

	// Real needle sprite art (4 hand-authored PNGs, see LoadNeedleTextures), replacing the earlier
	// flat-shaded procedural diamond silhouette. Composited into a single shared 2x2 atlas
	// Texture2D (NOT a Texture2DArray -- a plain Texture2D with auto-generated mips is a far more
	// common D3D11 resource/mip-gen combination, and this codebase already uses that exact pattern
	// successfully elsewhere, see Util::IconLoader.cpp). Loaded with a full auto-generated mip
	// chain (see LoadNeedleTextures) -- an earlier attempt at real sprite art used a single-mip
	// texture and read as a blurry smear at particle distance; this is the actual fix for that.
	ID3D11ShaderResourceView* needleTextureArraySrv = nullptr;
	ID3D11SamplerState* needleSampler = nullptr;

	/**
	 * @brief Loads the 4 needle sprite PNGs into needleTextureArraySrv (a shared 2x2 atlas) with a
	 * full mip chain.
	 *
	 * Uses stb_image (already a project dependency, see Util::IconLoader.cpp) + a manual
	 * D3D11_RESOURCE_MISC_GENERATE_MIPS texture + GenerateMips call, the same pattern
	 * Util::IconLoader.cpp already uses for UI icons -- the earlier real-sprite attempt skipped
	 * this and got a single-mip texture instead, which is what actually caused it to look bad.
	 */
	bool LoadNeedleTextures();

	// TEMPORARY DEBUG toggle (not persisted, deliberately outside Settings) -- see
	// PineNeedles::UpdateParticles() for what it does. Remove once the color question is settled.
	bool debugGiantNeedle = false;

	float accumulatedTime = 0.0f;

	/** @brief Creates the particle pool (zero-initialized), the per-frame emitter upload buffer, and loads the needle sprite textures. */
	virtual void SetupResources() override;

	/** @brief Draws the ImGui settings UI, including a live count of currently found emitters. */
	virtual void DrawSettings() override;

	virtual void LoadSettings(json& o_json) override;
	virtual void SaveSettings(json& o_json) override;
	virtual void RestoreDefaultSettings() override;

	/**
	 * @brief Rescans nearby loaded references for pine trees and refreshes `emitters`.
	 *
	 * Gated by a real-time TTL in Prepass(), not called every frame: RE::TES::
	 * ForEachReferenceInRange scans the whole loaded exterior grid around the player, which is
	 * cheap enough for a periodic refresh but not for a per-frame call.
	 */
	void RescanEmitters();

	/** @brief Releases the cached particle-update compute shader and draw shaders so they can be recompiled. */
	virtual void ClearShaderCache() override;

	/** @brief Returns the particle-update compute shader, compiling it on first use. */
	ID3D11ComputeShader* GetPineNeedleUpdateCS();
	ID3D11ComputeShader* pineNeedleUpdateCS = nullptr;

	/** @brief Uploads the current emitter list and dispatches the particle simulation. */
	void UpdateParticles();

	/** @brief Per-frame hook: TTL-gates RescanEmitters(), always runs UpdateParticles(). */
	virtual void Prepass() override;

	// Cached shaders for the world-space draw call.
	ID3D11VertexShader* pineNeedleVertexShader = nullptr;
	ID3D11PixelShader* pineNeedlePixelShader = nullptr;
	ID3D11VertexShader* GetPineNeedleVertexShader();
	ID3D11PixelShader* GetPineNeedlePixelShader();
	ID3D11BlendState* alphaBlendState = nullptr;
	ID3D11DepthStencilState* depthTestNoWriteState = nullptr;
	// Cull-none, rather than reasoning about the quad's winding order under the view-space
	// offset + projection: cheap for a handful of two-triangle quads, and removes an entire class
	// of "sprite invisible from some angles" bug.
	ID3D11RasterizerState* cullNoneRasterizerState = nullptr;

	/**
	 * @brief Draws every particle as a depth-tested, alpha-blended billboard quad.
	 *
	 * Called once per frame from Deferred::DeferredPasses(), right after opaque geometry and
	 * blended decals finish (the same injection point Effects11::DrawVolumetricRays uses) and
	 * before water/transparency rendering begins -- see the plan. Binds the real scene depth
	 * buffer (kMAIN) for occlusion against terrain/trees/buildings, saves and restores the small
	 * slice of pipeline state it touches so the vanilla rendering that follows is unaffected.
	 */
	void Draw();
};
