#pragma once

#include "Buffer.h"

/**
 * Prototype feature: runs a per-texel spring-damper simulation, forced by a scrolling 2D
 * noise field, representing locally-varying wind bend. RunGrass.hlsl samples the simulated
 * bend directly (instead of a single global wind vector or a stateless sine wave), so grass
 * snaps into gusts quickly but relaxes back to rest slowly, like a real blade's own elastic
 * return -- not a symmetric back-and-forth oscillation.
 */
struct WindField : Feature
{
public:
	virtual inline std::string GetName() override { return "Wind Field"; }
	virtual std::string GetDisplayName() override { return T("feature.wind_field.name", "Wind Field"); }
	virtual inline std::string GetShortName() override { return "WindField"; }
	virtual inline std::string_view GetShaderDefineName() override { return "WIND_FIELD"; }
	virtual std::string_view GetCategory() const override { return FeatureCategories::kGrass; }

	virtual std::pair<std::string, std::vector<std::string>> GetFeatureSummary() override
	{
		return { T("feature.wind_field.description", "Prototype: drives grass wind from a locally-varying gust field instead of a single global wind vector."),
			{ T("feature.wind_field.key_feature_1", "Compute-generated, scrolling gust noise") } };
	};

	/** @brief Returns true only for the Grass shader type. */
	bool HasShaderDefine(RE::BSShader::Type shaderType) override;

	// Defaults below match what's tuned into WindFieldUpdateCS.hlsl as of 2026-08-23 (found
	// interactively in the Wind Field Lab tool) -- these used to be file-scope `static const`
	// values baked into the shader; now live ImGui sliders (DrawSettings) uploaded via PerFrame
	// each frame so they can be retuned in-game without a rebuild.
	struct Settings
	{
		bool EnableWindField = 1;

		// Asymmetric rise/fall spring driving the per-texel bend simulation.
		float StiffnessRise = 400.0f;
		float DampingRise = 60.0f;
		float StiffnessFall = 150.0f;
		float DampingFall = 10.0f;

		// Traveling eddies (honami canopy wave).
		int EddyCount = 20;
		float EddyConvectionSpeed = 300.0f;
		float EddyWidth = 400.0f;
		float EddySharpness = 8.0f;

		float WindBaseline = 0.10f;

		// Per-blade Verlet chain. ChainWindAccelScaleMin/Max bracket is rescaled by the same ratio
		// as CHAIN_APPROX_BLADE_HEIGHT (WindFieldUpdateCS.hlsl) every time that's retuned -- see its
		// comment there for why (rescaled through 70 -> 55 -> 40 -> 50.3 -> 26.8 -> 44.6-unit blade
		// heights; the last is the first one measured against a screenshot with a known-height
		// reference in it, not a pure anatomical guess).
		//
		// ChainWindAccelScale and ChainDamping used to be single fixed values -- now both rise and
		// fall together, driven by the named wind-state system's "Intensity" (see kWindStates in
		// WindField.cpp), so the field's overall push/liveliness genuinely varies over time instead
		// of sitting at one constant forever. Defaults below are the ranges requested directly, not
		// derived from anything.
		float ChainWindAccelScaleMin = 300.0f;
		float ChainWindAccelScaleMax = 750.0f;
		float ChainStiffness = 0.60f;
		float ChainDampingMin = 0.500f;
		float ChainDampingMax = 0.900f;

		// Root-to-tip segment angle taper (degrees at root/tip, curve between them).
		float MaxRootAngleDeg = 10.0f;
		float MaxTipAngleDeg = 150.0f;
		float AngleTaperCurve = 0.05f;

		// How fast the local-turbulence noise layer itself scrolls along the prevailing wind
		// direction -- a second, independently tunable traveling band (typically smaller/faster)
		// riding on top of the eddies' own larger/slower one, instead of just morphing in place.
		float TurbulenceTravelSpeed = 220.0f;

		// How often (in-game hours) the named wind-state system (kWindStates in WindField.cpp)
		// picks a new state to transition toward. 1.5 is a deliberate choice, not a derived one:
		// windDir's own prevailing-direction change already uses a 2-hour interval, so 1.5 keeps the
		// two systems' rhythms close but not identical (an exact match would make "wind direction
		// changed" and "wind character changed" always coincide, reading as one event instead of
		// two independent ones). At Skyrim's default 20x timescale that's ~4.5 real-world minutes
		// per state change -- long enough that a calm or stormy spell is actually noticeable, short
		// enough to see several within a normal play session. Tune freely.
		float WindStrengthChangeIntervalHours = 1.5f;

		// How much Skyrim's own actual current weather (RE::Sky::currentWeather's WNAM wind-speed
		// byte, boosted a bit further when the weather is flagged Rainy/Snow) nudges the wind-state
		// pick toward states whose own Intensity matches -- see PickWindState in WindField.cpp. 0 =
		// the wind states cycle on their own independent clock with no relationship to the actual
		// weather (the original behavior); 1 = the real weather dominates the pick, so a real storm
		// makes a calm state essentially impossible to roll (still not a hard override -- Sturm can
		// still occur in clear weather at low probability, since some randomness stays even at full
		// influence). 0.6 is a starting guess, not a derived number -- tune by feel.
		float WeatherInfluence = 0.6f;

		// Gust audio: plays/modulates the current weather's own SNAM "wind" sound (RE::TESWeather::
		// SoundType::kWind) positioned on the player, in sync with the CPU-side gust-strength
		// estimate at the player's own position -- see UpdateGustAudio() in WindField.cpp. Reuses
		// the actual weather-defined wind sound (whatever the currently loaded weather mod ships)
		// rather than a hand-picked sound file, so it's correct for any weather setup.
		bool EnableGustAudio = true;
		// Gust-strength threshold (0..1, same 0..1 scale as the visual eddy forcing) above which
		// the sound starts playing; below it, silence. 0.35 is a starting guess -- tune by feel
		// against GustAudioMaxVolume below.
		float GustAudioThreshold = 0.35f;
		// Volume at full (1.0) gust strength; scales down toward 0 as strength approaches
		// GustAudioThreshold from above.
		float GustAudioMaxVolume = 0.8f;
		// Seconds for the audio-driving gust estimate to catch up to a sudden change -- smooths out
		// the CPU-side estimate's own frame-to-frame noise so volume doesn't flicker; too low reads
		// as jittery, too high reads as sluggish/late relative to what's visually happening.
		float GustAudioSmoothingTime = 0.6f;
	};

	struct alignas(16) PerFrame
	{
		float Time;
		float DeltaTime;
		// In-game hours elapsed (RE::Calendar::GetHoursPassed()) -- drives the prevailing wind
		// direction's discrete random changes in RunGrass.hlsl, tied to game time rather than
		// real time so it stays consistent across different game-speed/timescale settings.
		float GameHoursPassed;
		float pad0;

		float StiffnessRise;
		float DampingRise;
		float StiffnessFall;
		float DampingFall;

		uint32_t EddyCount;
		float EddyConvectionSpeed;
		float EddyWidth;
		float EddySharpness;

		float WindBaseline;
		float ChainStiffness;
		// Final, already-blended values (state multipliers/intensity applied in WindField::Update)
		// -- the shader itself no longer knows about named wind states, it just receives the result.
		float ChainWindAccelScale;
		float ChainDamping;

		float MaxRootAngleDeg;
		float MaxTipAngleDeg;
		float AngleTaperCurve;
		float TurbulenceTravelSpeed;
	};
	STATIC_ASSERT_ALIGNAS_16(PerFrame);

	// World-XY-to-heightmap-UV transform for TerrainShadows' own raw elevation heightmap
	// (globals::features::terrainShadows.texHeightMap), reached into directly so the chain's
	// ground-floor pass in WindFieldUpdateCS.hlsl can correct for real terrain slope instead of
	// assuming flat ground -- see UpdateWindFieldTexture(). Self-contained (this feature's own
	// cbuffer/texture slot, not a dependency on TerrainShadows' own per-frame binding) rather than
	// reusing SharedData::terraOccSettings, which would mean trusting that buffer is already bound
	// to the CS stage at the point this dispatch runs.
	struct alignas(16) TerrainInfo
	{
		float2 Scale;
		float2 Offset;
		// 1 / (pos1.z - pos0.z) -- turns a normalized heightmap texel delta into a real world-Z
		// delta by dividing by it. Not the same as TerrainShadows' own ZRange (that's the tighter
		// min/max range used only for its derived shadow-height texture).
		float ScaleZ;
		// 0 when no heightmap is loaded for the current worldspace -- Scale/Offset/ScaleZ are left
		// zeroed in that case, and the shader must skip the terrain correction entirely rather
		// than divide by a zero ScaleZ.
		float Valid;
		float pad0;
		float pad1;
	};
	STATIC_ASSERT_ALIGNAS_16(TerrainInfo);

	Settings settings;

	ConstantBuffer* perFrame = nullptr;
	ConstantBuffer* terrainInfo = nullptr;
	Texture2D* windFieldTexture = nullptr;
	// Ring-down envelope of |bend velocity|: jumps to a new peak instantly but decays on its own
	// slower timescale, so tip flutter (driven by this instead of raw velocity) doesn't cut off
	// the instant the main bend's velocity crosses zero at its peak -- see WindFieldUpdateCS.hlsl.
	Texture2D* flutterEnergyTexture = nullptr;
	// Per-cell chain of CHAIN_SEGMENTS (WindFieldUpdateCS.hlsl) connected segments -- a real
	// Verlet-integrated rod (position + previous position per node, packed x/y per array slice),
	// not one shared bend angle. A single scalar bend value fed into one arc formula can only ever
	// change how *fast* a vertex's curve turns, never which way -- an actual chain, where each
	// node has its own inertia and only loosely follows its neighbor, can show a real S while a
	// gust is still propagating from root to tip, the way a real blade does. RunGrass.hlsl samples
	// this directly (WindField::SampleChainPosition) instead of computing an arc from one bend
	// value; the underlying WindField/FlutterEnergy textures above still drive this chain's own
	// wind forcing and the separate tip-flutter wobble, so they stay in place unchanged.
	Texture2D* chainFieldTexture = nullptr;

	float accumulatedTime = 0.0f;

	// Which two named wind states (kWindStates in WindField.cpp) the field is currently blending
	// between, and how far along (0 = fully currentState, 1 = fully nextState) -- updated each
	// frame in Update(), read back by DrawSettings() purely for an in-game status readout.
	size_t currentWindStateIndex = 0;
	size_t nextWindStateIndex = 0;
	float windStateBlend = 0.0f;
	// Skyrim's actual current weather's wind-speed byte, normalized 0..1 (see PickWindState's use
	// site in Update()) -- cached purely for the DrawSettings() status readout.
	float lastWeatherIntensity = 0.0f;

	// Persistent handle for the gust sound -- kept alive (not re-acquired) across the whole time
	// it's audibly playing so SetVolume/SetPosition each frame modulate the same instance instead
	// of restarting it, and released the instant the gust estimate drops back below threshold.
	RE::BSSoundHandle gustSoundHandle;
	bool gustSoundPlaying = false;
	// Smoothed (see GustAudioSmoothingTime) version of the raw per-frame gust-strength estimate at
	// the player's position -- what SetVolume actually reads from, not the raw noisy value.
	float gustAudioSmoothed = 0.0f;
	// Cached so the sound descriptor is only re-resolved (walking TESWeather::sounds) when the
	// active weather form itself actually changes, not every frame.
	RE::TESWeather* cachedGustWeather = nullptr;
	RE::BGSSoundDescriptorForm* cachedGustSoundDescriptor = nullptr;

	/**
	 * @brief Plays/modulates the current weather's own wind sound in sync with a CPU-side estimate
	 * of gust strength at the player's position -- see WindField.cpp for the full derivation. Called
	 * from Update() with the same already-state-blended values just uploaded to the GPU, so the
	 * audio-driving estimate and what's actually rendered stay reasonably in agreement.
	 */
	void UpdateGustAudio(float dt, float gameHoursPassed, float eddyCount, float eddyWidth, float eddyConvectionSpeed, float eddySharpness);

	/** @brief Creates the wind field texture and its per-frame constant buffer. */
	virtual void SetupResources() override;

	/** @brief Draws the ImGui settings UI for the wind field prototype. */
	virtual void DrawSettings() override;

	virtual void LoadSettings(json& o_json) override;
	virtual void SaveSettings(json& o_json) override;
	virtual void RestoreDefaultSettings() override;

	/** @brief Releases the cached compute shader so it can be recompiled. */
	virtual void ClearShaderCache() override;

	/** @brief Returns the wind field update compute shader, compiling it on first use. */
	ID3D11ComputeShader* GetWindFieldUpdateCS();
	ID3D11ComputeShader* windFieldUpdateCS = nullptr;

	/** @brief Dispatches the compute shader that fills the wind field texture. */
	void UpdateWindFieldTexture();

	/**
	 * @brief Dispatches the wind field update and (re)binds the result for the vertex
	 * shader stage. Called from the BSGrassShader::SetupGeometry hook, immediately before
	 * grass actually draws -- unlike a generic once-per-frame Prepass, this guarantees
	 * nothing else rebinds our VS slots (t101/b6) in between.
	 */
	void Update();

	/** @brief Installs the BSGrassShader hook after all plugins have loaded. */
	virtual void PostPostLoad() override;

	struct Hooks
	{
		struct BSGrassShader_SetupGeometry
		{
			static void thunk(RE::BSShader* This, RE::BSRenderPass* Pass, uint32_t RenderFlags);
			static inline REL::Relocation<decltype(thunk)> func;
		};

		static void Install()
		{
			stl::write_vfunc<0x6, BSGrassShader_SetupGeometry>(RE::VTABLE_BSGrassShader[0]);
			logger::info("[WIND FIELD] Installed hooks");
		}
	};
};
