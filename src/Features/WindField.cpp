#include "WindField.h"

#include "Features/TerrainShadows.h"
#include "Globals.h"
#include "I18n/I18n.h"
#include "Utils/D3D.h"
#include "Utils/Game.h"
#include "WeatherManager.h"

#define I18N_KEY_PREFIX "feature.wind_field."

// Must match CHAIN_SEGMENTS in WindFieldUpdateCS.hlsl and RunGrass.hlsl exactly -- this is the
// chainFieldTexture's array size, and the shaders index into it assuming this many slices exist.
static constexpr UINT kChainSegments = 12;

// Named "wind moods" the field cycles between -- inspired directly by how weather mods pick a
// discrete weather from a list rather than driving everything off one continuous slider. Deliberately
// NOT hundreds of entries like a real weather mod: those hundreds are mostly combinatorial (season x
// precipitation x time-of-day x region) recombining a much smaller set of genuinely distinct moods,
// and grass wind has no analogous axes to combine over -- 8 hand-authored, clearly differentiated
// moods covers the same ground a weather mod's variety actually reads as.
//
// Each entry is a MULTIPLIER bundle applied on top of the user's own tuned Settings (EddyCount,
// EddyWidth, etc.), not an absolute override -- the user's hand-tuning stays meaningful as the
// field's baseline "personality" (Mult=1 in "Stetiger Wind" reproduces it exactly) while these add
// characteristic variety on top, the same way a real storm intensifies the local climate rather than
// replacing it. Intensity (0..1) is the one exception -- not a multiplier, it directly blends
// ChainWindAccelScale/ChainDamping between their own [Min,Max] Settings range (see Update()).
// Weight is relative selection likelihood, not required to sum to 1 (normalized in PickWindState) --
// "Stetiger Wind" is deliberately the most common entry, "Windstille"/"Orkanartig" deliberately rare
// bookends, matching how real weather spends most of its time unremarkable with occasional extremes.
struct WindStateBundle
{
	const char* Name;
	float EddyCountMult;
	float EddyWidthMult;
	float EddyConvectionSpeedMult;
	float EddySharpnessMult;
	float WindBaselineMult;
	float TurbulenceTravelSpeedMult;
	float Intensity;
	float Weight;
};

static constexpr WindStateBundle kWindStates[] = {
	// Name              EddyCnt EddyWid EddySpd EddySharp Baseline TurbSpd Intensity Weight
	{ "Windstille", 0.30f, 1.50f, 0.30f, 0.60f, 0.20f, 0.30f, 0.00f, 0.08f },
	{ "Leichte Brise", 0.70f, 1.20f, 0.60f, 0.80f, 0.60f, 0.60f, 0.15f, 0.22f },
	{ "Stetiger Wind", 1.00f, 1.00f, 1.00f, 1.00f, 1.00f, 1.00f, 0.35f, 0.28f },
	{ "Auffrischend", 1.20f, 0.90f, 1.30f, 1.10f, 1.10f, 1.20f, 0.50f, 0.15f },
	{ "Boeig", 1.50f, 0.60f, 1.60f, 1.40f, 1.00f, 1.50f, 0.55f, 0.12f },
	{ "Wirbelnd", 2.00f, 0.50f, 1.20f, 0.70f, 0.90f, 1.80f, 0.50f, 0.08f },
	{ "Sturm", 1.30f, 1.40f, 1.80f, 1.20f, 1.60f, 1.40f, 0.85f, 0.05f },
	{ "Orkanartig", 1.60f, 1.80f, 2.20f, 1.30f, 2.00f, 1.80f, 1.00f, 0.02f },
};
static constexpr size_t kNumWindStates = sizeof(kWindStates) / sizeof(kWindStates[0]);

// Deterministic weighted pick from kWindStates for a given (periodIndex, salt) pair -- salt lets
// the same periodIndex be hashed differently for "current" vs "next" state without them coinciding.
// Not cryptographic, just needs to scatter well enough that consecutive periodIndex values don't
// visibly correlate; matches the murmur3-style bit-mixing already used in the HLSL side (windDir,
// eddy spacing) closely enough in spirit without pulling that exact function into C++.
//
// weatherIntensity (0..1, from Skyrim's actual current weather -- see Update()) re-weights each
// state by how closely its own Intensity matches, via a Gaussian falloff, rather than hard-locking
// to whichever single state matches best -- real weather should make matching states much more
// likely, not the only possible outcome (a storm should be rare, not impossible, even in clear
// weather, and vice versa). weatherInfluence (Settings::WeatherInfluence) blends between the
// original unweighted-by-weather Weight (0) and the fully weather-reweighted version (1).
static size_t PickWindState(uint32_t periodIndex, uint32_t salt, float weatherIntensity, float weatherInfluence)
{
	uint32_t h = periodIndex * 0x9E3779B1u + salt * 0x85EBCA77u;
	h ^= h >> 16;
	h *= 0x7FEB352Du;
	h ^= h >> 15;
	h *= 0x846CA68Bu;
	h ^= h >> 16;
	float r = h / 4294967295.0f;

	static constexpr float kWeatherMatchSharpness = 6.0f;

	float effectiveWeights[kNumWindStates];
	float totalWeight = 0.0f;
	for (size_t i = 0; i < kNumWindStates; i++) {
		float intensityDelta = kWindStates[i].Intensity - weatherIntensity;
		float match = std::exp(-(intensityDelta * intensityDelta) * kWeatherMatchSharpness);
		effectiveWeights[i] = kWindStates[i].Weight * std::lerp(1.0f, match, weatherInfluence);
		totalWeight += effectiveWeights[i];
	}

	float target = r * totalWeight;
	float cumulative = 0.0f;
	for (size_t i = 0; i < kNumWindStates; i++) {
		cumulative += effectiveWeights[i];
		if (target <= cumulative)
			return i;
	}
	return kNumWindStates - 1;
}

// Exact port of Common/Random.hlsli's murmur3(uint3, seed) -- unlike PickWindState's own looser
// hash above, this one needs to match the GPU bit-for-bit: it's used below to recompute windDir on
// the CPU so the gust-audio estimate agrees with what WindFieldUpdateCS.hlsl actually rendered at
// this exact moment, not just a plausible-looking approximation of it.
static uint32_t Murmur3(uint32_t x, uint32_t y, uint32_t z, uint32_t seed)
{
	constexpr uint32_t c1 = 3432918353u;
	constexpr uint32_t c2 = 461845907u;
	auto rotl = [](uint32_t v, uint32_t r) { return (v << r) | (v >> (32u - r)); };
	auto mixOne = [&](uint32_t& h, uint32_t k) {
		k *= c1;
		k = rotl(k, 15u);
		k *= c2;
		h ^= k;
		h = rotl(h, 13u);
		h = h * 5u + 3864292196u;
	};

	uint32_t h = seed;
	mixOne(h, x);
	mixOne(h, y);
	mixOne(h, z);
	h ^= 12u;

	h ^= h >> 16;
	h *= 2246822507u;
	h ^= h >> 13;
	h *= 3266489917u;
	h ^= h >> 16;
	return h;
}

// CPU-side re-derivation of WindFieldUpdateCS.hlsl's traveling-eddy forcing at a single world XY
// position -- used by UpdateGustAudio to estimate how strong the visual gust is at the player's own
// feet, without a GPU readback (which would either stall the pipeline if done synchronously, or add
// a multi-frame latency/state-machine if done asynchronously -- not worth it for an audio trigger
// that only needs to be roughly, not frame-exactly, right). Deliberately only the *core* traveling-
// eddy term, not the regional eddy-width variation, direction jitter, or local-turbulence layers
// the actual shader also has -- those are secondary "flavor" on top of the dominant traveling-wave
// signal this reproduces, and replicating Perlin noise here too for a closer match isn't worth the
// added complexity for a threshold-triggered sound cue.
static float EstimateGustForcingAtPosition(float worldX, float worldY, float time, float gameHoursPassed, uint32_t eddyCount, float eddyWidth, float eddyConvectionSpeed, float eddySharpness)
{
	constexpr float kWorldSize = 8192.0f;
	constexpr float kTau = 6.283185307f;
	constexpr float kWindChangeIntervalHours = 2.0f;  // must match WindFieldUpdateCS.hlsl's kWindChangeIntervalHours

	float windPeriodT = gameHoursPassed / kWindChangeIntervalHours;
	auto windPeriodIndex = (uint32_t)std::floor(windPeriodT);
	float windPeriodFrac = windPeriodT - windPeriodIndex;
	uint32_t windHashA = Murmur3(windPeriodIndex, 0, 0, 0xA5A5A5A5u);
	uint32_t windHashB = Murmur3(windPeriodIndex + 1, 0, 0, 0xA5A5A5A5u);
	float windAngleA = (windHashA / 4294967295.0f) * kTau;
	float windAngleB = (windHashB / 4294967295.0f) * kTau;
	float windAngleDelta = windAngleB - windAngleA;
	windAngleDelta -= kTau * std::round(windAngleDelta / kTau);
	float windEase = windPeriodFrac * windPeriodFrac * (3.0f - 2.0f * windPeriodFrac);
	float windRandomAngle = windAngleA + windAngleDelta * windEase;
	float windDirX = std::cos(windRandomAngle);
	float windDirY = std::sin(windRandomAngle);

	auto wrapWorld = [](float v) {
		float w = std::fmod(v, kWorldSize);
		return w < 0.0f ? w + kWorldSize : w;
	};
	float wrappedX = wrapWorld(worldX);
	float wrappedY = wrapWorld(worldY);

	float alongWind = wrappedX * windDirX + wrappedY * windDirY;
	uint32_t clampedEddyCount = std::max(1u, eddyCount);
	float eddySpacing = kWorldSize / (float)clampedEddyCount;
	float eddyForcing = 0.0f;
	for (uint32_t i = 0; i < clampedEddyCount; i++) {
		uint32_t spacingHash = Murmur3(i, 3, 0, 0xDEC0DE55u);
		float spacingJitter = (spacingHash / 4294967295.0f - 0.5f) * eddySpacing * 0.7f;
		float eddyPos = std::fmod(time * eddyConvectionSpeed + i * eddySpacing + spacingJitter, kWorldSize);
		float d = alongWind - eddyPos;
		d -= kWorldSize * std::round(d / kWorldSize);
		eddyForcing = std::max(eddyForcing, std::exp(-(d * d) / (2.0f * eddyWidth * eddyWidth)));
	}
	return std::pow(std::clamp(eddyForcing, 0.0f, 1.0f), eddySharpness);
}

NLOHMANN_DEFINE_TYPE_NON_INTRUSIVE_WITH_DEFAULT(
	WindField::Settings,
	EnableWindField,
	StiffnessRise,
	DampingRise,
	StiffnessFall,
	DampingFall,
	EddyCount,
	EddyConvectionSpeed,
	EddyWidth,
	EddySharpness,
	WindBaseline,
	ChainWindAccelScaleMin,
	ChainWindAccelScaleMax,
	ChainStiffness,
	ChainDampingMin,
	ChainDampingMax,
	MaxRootAngleDeg,
	MaxTipAngleDeg,
	AngleTaperCurve,
	TurbulenceTravelSpeed,
	WindStrengthChangeIntervalHours,
	WeatherInfluence,
	EnableGustAudio,
	GustAudioThreshold,
	GustAudioMaxVolume,
	GustAudioSmoothingTime)

void WindField::DrawSettings()
{
	if (ImGui::TreeNodeEx(T(TKEY("wind_field"), "Wind Field"), ImGuiTreeNodeFlags_DefaultOpen)) {
		ImGui::Checkbox(T(TKEY("enable"), "Enable Wind Field"), (bool*)&settings.EnableWindField);

		ImGui::SeparatorText(T(TKEY("traveling_eddies"), "Wandernde Wirbel"));
		ImGui::SliderInt(T(TKEY("eddy_count"), "Anzahl Wirbel"), &settings.EddyCount, 1, 30);
		ImGui::SliderFloat(T(TKEY("eddy_speed"), "Wandergeschwindigkeit"), &settings.EddyConvectionSpeed, 10.0f, 600.0f, "%.0f u/s");
		ImGui::SliderFloat(T(TKEY("eddy_width"), "Wirbelbreite"), &settings.EddyWidth, 20.0f, 900.0f, "%.0f");
		ImGui::SliderFloat(T(TKEY("eddy_sharpness"), "Wirbelschärfe"), &settings.EddySharpness, 1.0f, 8.0f, "%.1f");
		ImGui::SliderFloat(T(TKEY("wind_baseline"), "Grundwind"), &settings.WindBaseline, 0.0f, 0.9f, "%.2f");
		ImGui::SliderFloat(T(TKEY("turbulence_travel_speed"), "Kräuselungs-Wandergeschw."), &settings.TurbulenceTravelSpeed, 0.0f, 800.0f, "%.0f u/s");

		ImGui::SeparatorText(T(TKEY("spring_rise"), "Feder — Anstieg (in die Böe)"));
		ImGui::SliderFloat(T(TKEY("stiffness_rise"), "Steifigkeit##rise"), &settings.StiffnessRise, 5.0f, 400.0f, "%.0f");
		ImGui::SliderFloat(T(TKEY("damping_rise"), "Dämpfung##rise"), &settings.DampingRise, 0.0f, 60.0f, "%.1f");

		ImGui::SeparatorText(T(TKEY("spring_fall"), "Feder — Rückfederung"));
		ImGui::SliderFloat(T(TKEY("stiffness_fall"), "Steifigkeit##fall"), &settings.StiffnessFall, 1.0f, 150.0f, "%.1f");
		ImGui::SliderFloat(T(TKEY("damping_fall"), "Dämpfung##fall"), &settings.DampingFall, 0.0f, 30.0f, "%.1f");

		ImGui::SeparatorText(T(TKEY("blade_chain"), "Halmkette"));
		ImGui::SliderFloat(T(TKEY("chain_stiffness"), "Ketten-Steifigkeit"), &settings.ChainStiffness, 0.05f, 1.0f, "%.2f");

		ImGui::SeparatorText(T(TKEY("gust_regime"), "Wind-Zustände (Windschub-/Dämpfungs-Spanne, siehe unten)"));
		ImGui::SliderFloat(T(TKEY("wind_accel_scale_min"), "Windschub-Stärke, min."), &settings.ChainWindAccelScaleMin, 0.0f, 2500.0f, "%.0f");
		ImGui::SliderFloat(T(TKEY("wind_accel_scale_max"), "Windschub-Stärke, max."), &settings.ChainWindAccelScaleMax, 0.0f, 2500.0f, "%.0f");
		ImGui::SliderFloat(T(TKEY("chain_damping_min"), "Ketten-Dämpfung, min."), &settings.ChainDampingMin, 0.5f, 0.999f, "%.3f");
		ImGui::SliderFloat(T(TKEY("chain_damping_max"), "Ketten-Dämpfung, max."), &settings.ChainDampingMax, 0.5f, 0.999f, "%.3f");
		ImGui::SliderFloat(T(TKEY("wind_strength_interval"), "Wechselintervall (Spielstunden)"), &settings.WindStrengthChangeIntervalHours, 0.25f, 6.0f, "%.2f h");
		ImGui::SliderFloat(T(TKEY("weather_influence"), "Einfluss des echten Wetters"), &settings.WeatherInfluence, 0.0f, 1.0f, "%.2f");
		if (windStateBlend < 0.02f || currentWindStateIndex == nextWindStateIndex) {
			ImGui::Text("Zustand: %s", kWindStates[currentWindStateIndex].Name);
		} else {
			ImGui::Text("Zustand: %s -> %s (%.0f%%)", kWindStates[currentWindStateIndex].Name, kWindStates[nextWindStateIndex].Name, windStateBlend * 100.0f);
		}
		ImGui::Text("Wetter-Windstärke: %.2f", lastWeatherIntensity);

		ImGui::SeparatorText(T(TKEY("gust_audio"), "Böen-Audio"));
		ImGui::Checkbox(T(TKEY("enable_gust_audio"), "Böen-Audio aktivieren"), &settings.EnableGustAudio);
		ImGui::SliderFloat(T(TKEY("gust_audio_threshold"), "Auslöseschwelle"), &settings.GustAudioThreshold, 0.0f, 1.0f, "%.2f");
		ImGui::SliderFloat(T(TKEY("gust_audio_max_volume"), "Maximale Lautstärke"), &settings.GustAudioMaxVolume, 0.0f, 1.0f, "%.2f");
		ImGui::SliderFloat(T(TKEY("gust_audio_smoothing"), "Glättungszeit (Sek.)"), &settings.GustAudioSmoothingTime, 0.05f, 3.0f, "%.2f s");
		if (gustSoundPlaying) {
			ImGui::Text("Böe hörbar (Stärke %.2f)", gustAudioSmoothed);
		} else {
			ImGui::Text("Stille (Stärke %.2f)", gustAudioSmoothed);
		}

		ImGui::SeparatorText(T(TKEY("segment_taper"), "Segmentwinkel-Verjüngung (Wurzel → Spitze)"));
		ImGui::SliderFloat(T(TKEY("root_angle"), "Wurzelwinkel (Segm. 1)"), &settings.MaxRootAngleDeg, 0.5f, 90.0f, "%.1f°");
		ImGui::SliderFloat(T(TKEY("tip_angle"), "Spitzenwinkel (letztes Segm.)"), &settings.MaxTipAngleDeg, 0.5f, 360.0f, "%.1f°");
		ImGui::SliderFloat(T(TKEY("taper_curve"), "Verjüngungskurve"), &settings.AngleTaperCurve, 0.05f, 10.0f, "%.2f");

		ImGui::TreePop();
	}
}

void WindField::Update()
{
	if (!settings.EnableWindField)
		return;

	static Util::FrameChecker frameChecker;
	if (!frameChecker.IsNewFrame())
		return;

	// Deliberately not gated by GameIsPaused(): unlike the old sine model (which rode the
	// engine's own always-advancing WindTimer), this clock is our only time source, and the
	// whole simulation depends on it never stopping -- if a pause/menu flag ever got stuck
	// true after a loading transition, the noise target would freeze and the spring would
	// settle into a fixed pose and stay there forever. Grass swaying softly behind a paused
	// menu is harmless; a permanently frozen wind field is not.
	float dt = *globals::game::deltaTime;
	accumulatedTime += dt;

	float gameHoursPassed = 0.0f;
	if (auto calendar = RE::Calendar::GetSingleton())
		gameHoursPassed = calendar->GetHoursPassed();

	// Real Skyrim weather, normalized 0..1 -- ties the wind-state pick below to what the sky is
	// actually doing instead of running on a fully independent clock. weather->data.windSpeed is
	// the WNAM byte on the weather record itself (0..255, same normalization CSEditor.cpp already
	// uses for its own wind-speed readout), not RE::Sky::windSpeed (a separate, differently-scaled
	// runtime value) -- deliberately not blending against sky->lastWeather/currentWeatherPct here,
	// since this only feeds a per-interval *bias* that itself still gets smoothly eased, a brief
	// lag across a weather transition isn't perceptible. Rainy/Snow get an extra push since those
	// read as "stormy" even at a moderate wind-speed byte.
	float weatherIntensity = 0.0f;
	if (auto sky = globals::game::sky) {
		if (auto weather = sky->currentWeather) {
			weatherIntensity = weather->data.windSpeed / 255.0f;
			if (weather->data.flags.any(RE::TESWeather::WeatherDataFlag::kRainy, RE::TESWeather::WeatherDataFlag::kSnow))
				weatherIntensity = std::min(1.0f, weatherIntensity * 1.3f + 0.1f);
		}
	}
	lastWeatherIntensity = weatherIntensity;

	// Named wind-state blend: pick the state for the current interval and the one for the next,
	// then smoothly ease between their multiplier bundles across the interval -- same discrete-
	// random-target + smoothstep-eased-transition shape as windDir's own prevailing-direction change
	// (WindFieldUpdateCS.hlsl), just computed here in C++ where a table of named structs is easy,
	// rather than replicating an array-of-structs pick in HLSL. Only the final, already-blended
	// numbers get uploaded below -- the shader has no notion of "Sturm" or "Windstille" at all.
	float windStrengthPeriodT = gameHoursPassed / std::max(settings.WindStrengthChangeIntervalHours, 0.01f);
	uint32_t windStrengthPeriodIndex = (uint32_t)std::floor(windStrengthPeriodT);
	float windStrengthFrac = windStrengthPeriodT - windStrengthPeriodIndex;
	float windStrengthEase = windStrengthFrac * windStrengthFrac * (3.0f - 2.0f * windStrengthFrac);  // smoothstep

	currentWindStateIndex = PickWindState(windStrengthPeriodIndex, 1, weatherIntensity, settings.WeatherInfluence);
	nextWindStateIndex = PickWindState(windStrengthPeriodIndex + 1, 1, weatherIntensity, settings.WeatherInfluence);
	windStateBlend = windStrengthEase;
	const WindStateBundle& stateA = kWindStates[currentWindStateIndex];
	const WindStateBundle& stateB = kWindStates[nextWindStateIndex];

	float eddyCountMult = std::lerp(stateA.EddyCountMult, stateB.EddyCountMult, windStrengthEase);
	float eddyWidthMult = std::lerp(stateA.EddyWidthMult, stateB.EddyWidthMult, windStrengthEase);
	float eddySpeedMult = std::lerp(stateA.EddyConvectionSpeedMult, stateB.EddyConvectionSpeedMult, windStrengthEase);
	float eddySharpnessMult = std::lerp(stateA.EddySharpnessMult, stateB.EddySharpnessMult, windStrengthEase);
	float baselineMult = std::lerp(stateA.WindBaselineMult, stateB.WindBaselineMult, windStrengthEase);
	float turbulenceSpeedMult = std::lerp(stateA.TurbulenceTravelSpeedMult, stateB.TurbulenceTravelSpeedMult, windStrengthEase);
	float intensity = std::lerp(stateA.Intensity, stateB.Intensity, windStrengthEase);

	PerFrame perFrameData{};
	perFrameData.Time = accumulatedTime;
	perFrameData.DeltaTime = dt;
	perFrameData.GameHoursPassed = gameHoursPassed;
	perFrameData.StiffnessRise = settings.StiffnessRise;
	perFrameData.DampingRise = settings.DampingRise;
	perFrameData.StiffnessFall = settings.StiffnessFall;
	perFrameData.DampingFall = settings.DampingFall;
	perFrameData.EddyCount = (uint32_t)std::max(1, (int)std::lround(settings.EddyCount * eddyCountMult));
	perFrameData.EddyConvectionSpeed = settings.EddyConvectionSpeed * eddySpeedMult;
	perFrameData.EddyWidth = settings.EddyWidth * eddyWidthMult;
	perFrameData.EddySharpness = settings.EddySharpness * eddySharpnessMult;
	perFrameData.WindBaseline = std::clamp(settings.WindBaseline * baselineMult, 0.0f, 0.95f);
	perFrameData.ChainWindAccelScale = std::lerp(settings.ChainWindAccelScaleMin, settings.ChainWindAccelScaleMax, intensity);
	perFrameData.ChainStiffness = settings.ChainStiffness;
	perFrameData.ChainDamping = std::lerp(settings.ChainDampingMin, settings.ChainDampingMax, intensity);
	perFrameData.MaxRootAngleDeg = settings.MaxRootAngleDeg;
	perFrameData.MaxTipAngleDeg = settings.MaxTipAngleDeg;
	perFrameData.AngleTaperCurve = settings.AngleTaperCurve;
	perFrameData.TurbulenceTravelSpeed = settings.TurbulenceTravelSpeed * turbulenceSpeedMult;
	perFrame->Update(perFrameData);

	UpdateGustAudio(dt, gameHoursPassed, (float)perFrameData.EddyCount, perFrameData.EddyWidth, perFrameData.EddyConvectionSpeed, perFrameData.EddySharpness);

	UpdateWindFieldTexture();

	auto context = globals::d3d::context;

	ID3D11Buffer* buffers[1] = { perFrame->CB() };
	context->VSSetConstantBuffers(6, ARRAYSIZE(buffers), buffers);

	ID3D11ShaderResourceView* srvs[] = { windFieldTexture->srv.get(), flutterEnergyTexture->srv.get(), chainFieldTexture->srv.get() };
	context->VSSetShaderResources(101, ARRAYSIZE(srvs), srvs);
}

void WindField::UpdateGustAudio(float dt, float gameHoursPassed, float eddyCount, float eddyWidth, float eddyConvectionSpeed, float eddySharpness)
{
	if (!settings.EnableGustAudio) {
		if (gustSoundPlaying) {
			gustSoundHandle.FadeOutAndRelease(400);
			gustSoundPlaying = false;
		}
		gustAudioSmoothed = 0.0f;
		return;
	}

	auto player = globals::game::player;
	if (!player)
		return;

	auto playerPos = player->GetPosition();
	float rawGust = EstimateGustForcingAtPosition(playerPos.x, playerPos.y, accumulatedTime, gameHoursPassed, (uint32_t)eddyCount, eddyWidth, eddyConvectionSpeed, eddySharpness);

	// Exponential smoothing toward the raw per-frame estimate, expressed as a time constant (not a
	// flat per-frame blend factor) so the smoothing feel doesn't change with framerate.
	float smoothingTime = std::clamp(settings.GustAudioSmoothingTime, 0.01f, 10.0f);
	float alpha = 1.0f - std::exp(-dt / smoothingTime);
	gustAudioSmoothed += (rawGust - gustAudioSmoothed) * alpha;

	// Resolve the current weather's own SNAM wind sound -- re-walked only when the weather form
	// itself actually changes (WeatherManager already tracks/caches this properly across the
	// engine's own transition quirks, see its GetCurrentWeathers() doc comment), not every frame.
	auto currentWeathers = WeatherManager::GetSingleton()->GetCurrentWeathers();
	if (currentWeathers.currentWeather != cachedGustWeather) {
		cachedGustWeather = currentWeathers.currentWeather;
		cachedGustSoundDescriptor = nullptr;
		if (cachedGustWeather) {
			for (auto* soundEntry : cachedGustWeather->sounds) {
				if (soundEntry && soundEntry->type.any(RE::TESWeather::SoundType::kWind)) {
					cachedGustSoundDescriptor = RE::TESForm::LookupByID<RE::BGSSoundDescriptorForm>(soundEntry->soundFormID);
					break;
				}
			}
		}
	}

	bool shouldPlay = gustAudioSmoothed >= settings.GustAudioThreshold && cachedGustSoundDescriptor != nullptr;

	if (shouldPlay && !gustSoundPlaying) {
		auto audioManager = RE::BSAudioManager::GetSingleton();
		if (audioManager && audioManager->GetSoundHandle(gustSoundHandle, cachedGustSoundDescriptor)) {
			// Follow the player's own 3D node (not a one-time SetPosition snapshot) so the sound
			// stays correctly positioned as the player moves for as long as the gust lasts.
			if (auto* node = player->Get3D())
				gustSoundHandle.SetObjectToFollow(node);
			else
				gustSoundHandle.SetPosition(playerPos);
			gustSoundHandle.SetVolume(0.0f);
			gustSoundHandle.Play();
			gustSoundPlaying = true;
		}
	} else if (!shouldPlay && gustSoundPlaying) {
		gustSoundHandle.FadeOutAndRelease(600);
		gustSoundPlaying = false;
	}

	if (gustSoundPlaying) {
		// Remaps [Threshold, 1] to [0, GustAudioMaxVolume] -- right at the threshold it's near-
		// silent (that's the point of a threshold with a soft ramp instead of a hard on/off), full
		// GustAudioMaxVolume only once the estimate is genuinely strong.
		float range = std::max(1.0f - settings.GustAudioThreshold, 0.01f);
		float t = std::clamp((gustAudioSmoothed - settings.GustAudioThreshold) / range, 0.0f, 1.0f);
		gustSoundHandle.SetVolume(t * settings.GustAudioMaxVolume);
	}
}

void WindField::PostPostLoad()
{
	Hooks::Install();
}

void WindField::Hooks::BSGrassShader_SetupGeometry::thunk(RE::BSShader* This, RE::BSRenderPass* Pass, uint32_t RenderFlags)
{
	globals::features::windField.Update();
	func(This, Pass, RenderFlags);
}

void WindField::LoadSettings(json& o_json)
{
	settings = o_json;
}

void WindField::SaveSettings(json& o_json)
{
	o_json = settings;
}

void WindField::RestoreDefaultSettings()
{
	settings = {};
}

void WindField::SetupResources()
{
	perFrame = new ConstantBuffer(ConstantBufferDesc<PerFrame>());
	terrainInfo = new ConstantBuffer(ConstantBufferDesc<TerrainInfo>());

	D3D11_TEXTURE2D_DESC texDesc = {
		.Width = 128,
		.Height = 128,
		.MipLevels = 1,
		.ArraySize = 1,
		// R32_UINT: low 16 bits = simulated bend (f16), high 16 bits = bend velocity (f16).
		// The simulation reads back its own previous value every dispatch (a typed UAV load),
		// which D3D11 only *guarantees* support for on R32_FLOAT/R32_UINT/R32_SINT -- anything
		// else (e.g. R16G16_FLOAT) can silently read back zero on hardware without the optional
		// "extended typed UAV load" support, which stalls the whole simulation at rest.
		.Format = DXGI_FORMAT_R32_UINT,
		.SampleDesc = { .Count = 1 },
		.Usage = D3D11_USAGE_DEFAULT,
		.BindFlags = D3D11_BIND_SHADER_RESOURCE | D3D11_BIND_UNORDERED_ACCESS
	};

	D3D11_SHADER_RESOURCE_VIEW_DESC srvDesc = {
		.Format = texDesc.Format,
		.ViewDimension = D3D11_SRV_DIMENSION_TEXTURE2D,
		.Texture2D = {
			.MostDetailedMip = 0,
			.MipLevels = 1 }
	};

	D3D11_UNORDERED_ACCESS_VIEW_DESC uavDesc = {
		.Format = texDesc.Format,
		.ViewDimension = D3D11_UAV_DIMENSION_TEXTURE2D,
		.Texture2D = { .MipSlice = 0 }
	};

	windFieldTexture = new Texture2D(texDesc);
	windFieldTexture->CreateSRV(srvDesc);
	windFieldTexture->CreateUAV(uavDesc);

	// Texture content is otherwise undefined on creation; the spring simulation reads its own
	// previous-frame state back every dispatch, so it needs a defined (at-rest) starting point.
	UINT clearColorUint[4] = { 0, 0, 0, 0 };
	globals::d3d::context->ClearUnorderedAccessViewUint(windFieldTexture->uav.get(), clearColorUint);

	// Single-channel scalar, so plain R32_FLOAT (also in D3D11's guaranteed-typed-UAV-load set)
	// rather than the bend/velocity texture's packed-uint trick -- see WindFieldUpdateCS.hlsl for
	// what this stores and why it exists as a separate texture instead of a third packed value.
	D3D11_TEXTURE2D_DESC flutterTexDesc = texDesc;
	flutterTexDesc.Format = DXGI_FORMAT_R32_FLOAT;

	D3D11_SHADER_RESOURCE_VIEW_DESC flutterSrvDesc = srvDesc;
	flutterSrvDesc.Format = flutterTexDesc.Format;

	D3D11_UNORDERED_ACCESS_VIEW_DESC flutterUavDesc = uavDesc;
	flutterUavDesc.Format = flutterTexDesc.Format;

	flutterEnergyTexture = new Texture2D(flutterTexDesc);
	flutterEnergyTexture->CreateSRV(flutterSrvDesc);
	flutterEnergyTexture->CreateUAV(flutterUavDesc);

	float clearColorFloat[4] = { 0.0f, 0.0f, 0.0f, 0.0f };
	globals::d3d::context->ClearUnorderedAccessViewFloat(flutterEnergyTexture->uav.get(), clearColorFloat);

	// One array slice per chain node (segment 1..CHAIN_SEGMENTS; the root, segment 0, is always
	// (0,0) and isn't stored). Each texel packs this node's current (x, y) position in the low 16
	// bits of each component and its *previous* frame's (x, y) in the high 16 bits -- the same
	// f16-pair packing trick as windFieldTexture's bend+velocity, just two components (R32G32)
	// instead of one, since Verlet integration needs both the current and previous position to
	// derive an implicit velocity.
	D3D11_TEXTURE2D_DESC chainTexDesc = texDesc;
	chainTexDesc.ArraySize = kChainSegments;
	chainTexDesc.Format = DXGI_FORMAT_R32G32_UINT;

	D3D11_SHADER_RESOURCE_VIEW_DESC chainSrvDesc = {
		.Format = chainTexDesc.Format,
		.ViewDimension = D3D11_SRV_DIMENSION_TEXTURE2DARRAY,
		.Texture2DArray = {
			.MostDetailedMip = 0,
			.MipLevels = 1,
			.FirstArraySlice = 0,
			.ArraySize = kChainSegments }
	};

	D3D11_UNORDERED_ACCESS_VIEW_DESC chainUavDesc = {
		.Format = chainTexDesc.Format,
		.ViewDimension = D3D11_UAV_DIMENSION_TEXTURE2DARRAY,
		.Texture2DArray = {
			.MipSlice = 0,
			.FirstArraySlice = 0,
			.ArraySize = kChainSegments }
	};

	chainFieldTexture = new Texture2D(chainTexDesc);
	chainFieldTexture->CreateSRV(chainSrvDesc);
	chainFieldTexture->CreateUAV(chainUavDesc);

	// All-zero means every node starts bunched up exactly at the root, not upright -- but the
	// chain's own bending-relax + length-preservation passes unfurl it into a normal resting rod
	// within the first handful of dispatches (each pass only needs the segment below it to have
	// already separated from *its* own root to know which way to extend), so this is a brief,
	// self-resolving startup transient rather than a state that needs seeding "correctly."
	UINT chainClearColorUint[4] = { 0, 0, 0, 0 };
	globals::d3d::context->ClearUnorderedAccessViewUint(chainFieldTexture->uav.get(), chainClearColorUint);
}

bool WindField::HasShaderDefine(RE::BSShader::Type shaderType)
{
	switch (shaderType) {
	case RE::BSShader::Type::Grass:
		return true;
	default:
		return false;
	}
}

void WindField::ClearShaderCache()
{
	if (windFieldUpdateCS)
		windFieldUpdateCS->Release();
	windFieldUpdateCS = nullptr;
}

ID3D11ComputeShader* WindField::GetWindFieldUpdateCS()
{
	if (!windFieldUpdateCS) {
		logger::debug("Compiling WindFieldUpdateCS");
		windFieldUpdateCS = static_cast<ID3D11ComputeShader*>(Util::CompileShader(L"Data\\Shaders\\WindField\\WindFieldUpdateCS.hlsl", {}, "cs_5_0"));
	}
	return windFieldUpdateCS;
}

void WindField::UpdateWindFieldTexture()
{
	auto context = globals::d3d::context;

	ID3D11Buffer* buffers[1] = { perFrame->CB() };
	context->CSSetConstantBuffers(0, 1, buffers);

	// Real terrain elevation for the chain's ground-floor pass, reached directly into
	// TerrainShadows' own already-loaded heightmap rather than duplicating the load -- re-derived
	// fresh every dispatch (never cached) since texHeightMap's SRV goes dangling across a
	// worldspace change. Left all-zero/Valid=0 when no heightmap covers the current worldspace,
	// which the shader must treat as "skip the correction, behave exactly as before."
	auto& terrainShadows = globals::features::terrainShadows;
	TerrainInfo terrainData{};
	ID3D11ShaderResourceView* terrainHeightSrv = nullptr;
	if (terrainShadows.loaded && terrainShadows.IsHeightMapReady()) {
		auto* hm = terrainShadows.cachedHeightmap;
		float2 invScale = float2(hm->pos1.x - hm->pos0.x, hm->pos1.y - hm->pos0.y);
		terrainData.Scale = float2(1.0f / invScale.x, 1.0f / invScale.y);
		terrainData.Offset = float2(-hm->pos0.x * terrainData.Scale.x, -hm->pos0.y * terrainData.Scale.y);
		terrainData.ScaleZ = 1.0f / (hm->pos1.z - hm->pos0.z);
		terrainData.Valid = 1.0f;
		terrainHeightSrv = terrainShadows.texHeightMap->srv.get();
	}
	terrainInfo->Update(terrainData);
	ID3D11Buffer* terrainBuffers[1] = { terrainInfo->CB() };
	context->CSSetConstantBuffers(1, 1, terrainBuffers);
	ID3D11ShaderResourceView* terrainSrvs[1] = { terrainHeightSrv };
	context->CSSetShaderResources(0, 1, terrainSrvs);

	ID3D11UnorderedAccessView* uavs[] = { windFieldTexture->uav.get(), flutterEnergyTexture->uav.get(), chainFieldTexture->uav.get() };
	context->CSSetUnorderedAccessViews(0, ARRAYSIZE(uavs), uavs, nullptr);

	context->CSSetShader(GetWindFieldUpdateCS(), nullptr, 0);
	globals::profiler->BeginPass("WindField::WindFieldUpdate");
	context->Dispatch(128 / 8, 128 / 8, 1);
	globals::profiler->EndPass();

	context->CSSetShader(nullptr, nullptr, 0);

	ID3D11UnorderedAccessView* null_uavs[3] = { nullptr, nullptr, nullptr };
	context->CSSetUnorderedAccessViews(0, ARRAYSIZE(null_uavs), null_uavs, nullptr);

	ID3D11ShaderResourceView* null_srvs[1] = { nullptr };
	context->CSSetShaderResources(0, 1, null_srvs);
}
#undef I18N_KEY_PREFIX
