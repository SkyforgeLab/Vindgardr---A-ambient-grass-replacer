#include "Common/Math.hlsli"
#include "Common/Random.hlsli"

// Must byte-match WindField.h's PerFrame struct exactly -- everything below Time/DeltaTime/
// GameHoursPassed/pad0 used to be file-scope `static const` values, hand-tuned by rebuilding and
// relaunching per attempt (or via the Wind Field Lab's offline port) and then baked in here. Now
// live ImGui sliders (WindField::DrawSettings) so they can be retuned in-game without a rebuild.
cbuffer PerFrameCB : register(b0)
{
	float Time;
	float DeltaTime;
	// In-game hours elapsed -- drives the prevailing wind direction (see windDir below), kept in
	// sync with RunGrass.hlsl's CalculateWindDisplacement, which derives the same value from the
	// same field independently rather than this shader passing it over explicitly.
	float GameHoursPassed;
	float pad0;

	float StiffnessRise;
	float DampingRise;
	float StiffnessFall;
	float DampingFall;

	uint EddyCount;
	float EddyConvectionSpeed;
	float EddyWidth;
	float EddySharpness;

	float WindBaseline;
	float ChainStiffness;
	// Already-blended final values -- WindField::Update() picks and blends between named wind
	// states (kWindStates in WindField.cpp, weather-mod-style: Windstille, Sturm, etc.) and uploads
	// the result here; this shader has no notion of "which state" is active, only these numbers.
	// EddyCount/EddyWidth/EddyConvectionSpeed/EddySharpness/WindBaseline/TurbulenceTravelSpeed above
	// and below are likewise already state-adjusted before upload.
	float ChainWindAccelScale;
	float ChainDamping;

	// Degrees, not radians -- converted where used below (maxRootAngle/maxTipAngle) so the ImGui
	// sliders can show plain human-readable degrees, matching the Wind Field Lab tool.
	float MaxRootAngleDeg;
	float MaxTipAngleDeg;
	float AngleTaperCurve;
	// World units/second the local-turbulence noise layer itself scrolls along windDir -- see its
	// use site below for why this exists (turns that layer from evolving-in-place into a second,
	// smaller/faster traveling band on top of the eddies' own larger/slower one).
	float TurbulenceTravelSpeed;
}

// Must byte-match WindField.h's TerrainInfo struct exactly. World-XY-to-heightmap-UV transform
// for TerrainShadows' own raw elevation heightmap (bound below), reached into directly from
// WindField::UpdateWindFieldTexture() -- see that function's comment for why this is its own
// self-contained cbuffer/texture slot rather than a dependency on TerrainShadows' own binding.
cbuffer TerrainCB : register(b1)
{
	float2 TerrainScale;
	float2 TerrainOffset;
	float TerrainScaleZ;
	float TerrainValid;  // 0 when no heightmap covers the current worldspace -- skip the correction entirely
	float terrainPad0;
	float terrainPad1;
}

// Real terrain elevation (TerrainShadows' own heightmap, not anything this feature loads itself)
// -- used only to correct the chain's ground-floor pass for real slope, see main() below. Left
// unbound (reads back 0 everywhere) when TerrainValid is 0, which is fine since it's never
// sampled in that case.
Texture2D<float> TerrainHeight : register(t0);

// Low 16 bits = simulated bend (0 = resting upright, 1 = fully bent downwind, packed as f16),
// high 16 bits = bend velocity (f16). Packed into one R32_UINT texel rather than a two-channel
// float texture because R32_UINT is the only format D3D11 guarantees supports typed UAV loads
// on all hardware -- this shader reads back its own previous value every dispatch.
RWTexture2D<uint> WindField : register(u0);

// The raw, unfiltered wind force at this position (same value as "target" below) -- kept as its
// own texture instead of a third value packed into WindField. See the write site below for why
// this, and not bend velocity, is what should drive secondary effects like tip flutter.
RWTexture2D<float> FlutterEnergy : register(u1);

// One array slice per chain node (segment 1..CHAIN_SEGMENTS along a blade's height; the root,
// segment 0, is always (0,0) and isn't stored). x = packed(current.x, previous.x), y =
// packed(current.y, previous.y), each an f16 pair in the low/high 16 bits -- Verlet integration
// needs both the current and previous position to derive an implicit velocity, same trick as
// WindField's bend+velocity packing above, just doubled for a 2D position.
RWTexture2DArray<uint2> ChainField : register(u2);

static const uint TEXTURE_SIZE = 128;
static const float WORLD_SIZE = 8192.0;   // world units covered by one tile before it repeats
static const float NOISE_SCALE = 1.0 / 2048.0;
// How fast the forcing noise itself evolves over time. Under the old sine-wave model this only
// modulated a constantly-oscillating wave's amplitude, so a slow value (0.05) still looked lively
// -- the wave itself kept moving. Now the spring below has nothing else to react to: at 0.05 the
// noise barely changes over tens of seconds, so after the spring's first quick settle there is no
// new target left to chase and grass reads as frozen. This needs to be fast enough for the gust
// target to keep shifting on a several-second timescale, which is what actually keeps the spring
// (and the grass) moving.
static const float ANIM_SPEED = 0.35;

// Asymmetric spring: stiff while bending further into a gust (a real blade snaps into wind
// force quickly), soft while relaxing back toward rest once the force drops (nothing but the
// blade's own elasticity pulls it back).
//
// Damping ratio zeta = damping / (2*sqrt(stiffness)) is what actually decides whether this looks
// alive or mechanical. Live-tunable via StiffnessRise/DampingRise/StiffnessFall/DampingFall above
// (WindField::DrawSettings) -- found interactively in the Wind Field Lab tool (a live port of this
// exact simulation to a browser canvas + scope graph, built specifically so this could be tuned by
// eye in seconds instead of a multi-minute Skyrim rebuild/relaunch cycle per attempt).

// Traveling eddies (honami / Kelvin-Helmholtz-style canopy wave): real wind over a grass field
// isn't a uniform pressure that hits every blade at once -- the sharp speed shear between the
// fast air above the canopy and the slow, blade-drag-dominated air within it rolls up into
// coherent vortices that travel downwind at roughly the mean of those two speeds (Raupach,
// Finnigan & Brunet 1996's "mixing-layer" analogy for canopy turbulence). Each vortex locally
// pushes down the blades under it; because the vortex is moving, so is the patch of bent grass --
// that's the rolling wave real fields show (visible reference: a small Verlet-based grass sim
// with explicit traveling Gaussian "eddies" driving a damped-spring blade, which is the model
// this section ports). Modeled as a handful of Gaussian pressure pulses marching along the
// prevailing wind direction, wrapping around once they clear the tile so a steady stream keeps
// passing through.
// EddyCount/EddyConvectionSpeed/EddyWidth/EddySharpness above are all live-tunable, found
// interactively in the Wind Field Lab tool alongside the spring constants above -- many, fairly
// narrow, fast-traveling eddies read as noticeably better than the earlier hand-guessed set.

// Per-blade bend chain: a single scalar "bend" fed into one arc formula (what RunGrass.hlsl used
// to do) can only ever change how *fast* a vertex's curve turns, never which *way* -- it's still
// one number driving one monotonic formula, so it can never show a genuine S while a gust is still
// propagating up the blade. A real connected chain can: each node has its own inertia and only
// loosely follows its neighbor (Verlet integration + a bending-stiffness relax pass + a length-
// preservation pass -- the same technique, and the same constant names, as the reference honami
// simulation this ports: https://www.iryoku.com type Verlet grass sims). Segment length is in
// world units and MUST match RunGrass.hlsl's kApproxBladeHeight / CHAIN_SEGMENTS so the chain's
// own physical scale lines up with what the mesh actually renders.
// Must match kChainSegments in WindField.cpp exactly (sizes the ChainField texture array) and
// CHAIN_SEGMENTS in WindField.hlsli.
static const uint CHAIN_SEGMENTS = 12;
// See RunGrass.hlsl's kApproxBladeHeight for the full story -- generate_grass_tuft.py's blade
// size constants are scaled to match this value, not the other way around. Must match there.
// Third calibration attempt -- see generate_grass_tuft.py's BLADE_HEIGHT_MAX comment for the full
// history. This one is measured directly against a screenshot showing both the actual deployed
// mesh height and the target height on the same character (ratio 42.6/66.8), not an anatomical
// guess with no ground truth in the shot. Tracks BLADE_HEIGHT_MAX scaled up by its own ~0.954
// ratio to kApproxBladeHeight. Must match kApproxBladeHeight in RunGrass.hlsl exactly.
static const float CHAIN_APPROX_BLADE_HEIGHT = 44.6;
static const float CHAIN_SEG_LEN = CHAIN_APPROX_BLADE_HEIGHT / CHAIN_SEGMENTS;
// ChainStiffness above is live-tunable directly; ChainWindAccelScale/ChainDamping arrive already
// blended by WindField::Update()'s named wind-state system (WindField.cpp's kWindStates) from their
// own live-tunable [Min,Max] Settings range. ChainWindAccelScale's range was originally scaled down
// from 2000 by the same 70/110 ratio as CHAIN_APPROX_BLADE_HEIGHT, so the chain bends to the same
// angles as before at the new smaller size (see kApproxBladeHeight's comment) -- if
// CHAIN_APPROX_BLADE_HEIGHT is ever retuned again, rescale ChainWindAccelScaleMin/Max (in
// WindField.h's Settings) by the same ratio too.

[numthreads(8, 8, 1)] void main(uint3 dispatchThreadId
								 : SV_DispatchThreadID) {
	float2 worldPos = (dispatchThreadId.xy + 0.5) / TEXTURE_SIZE * WORLD_SIZE;

	// Same prevailing-direction derivation as RunGrass.hlsl's CalculateWindDisplacement -- a pure
	// function of GameHoursPassed, so both shaders land on the identical direction independently.
	// Continuously eases from the current target heading to the next one across each interval
	// (smoothstep, shortest angular path) instead of snapping instantly at the boundary.
	const float kWindChangeIntervalHours = 2.0;
	float windPeriodT = GameHoursPassed / kWindChangeIntervalHours;
	uint windPeriodIndex = (uint)floor(windPeriodT);
	float windPeriodFrac = windPeriodT - windPeriodIndex;
	uint windHashA = Random::murmur3(uint3(windPeriodIndex, 0, 0), 0xA5A5A5A5u);
	uint windHashB = Random::murmur3(uint3(windPeriodIndex + 1, 0, 0), 0xA5A5A5A5u);
	float windAngleA = (windHashA / 4294967295.0) * Math::TAU;
	float windAngleB = (windHashB / 4294967295.0) * Math::TAU;
	float windAngleDelta = windAngleB - windAngleA;
	windAngleDelta -= Math::TAU * round(windAngleDelta / Math::TAU);  // shortest path, not the long way around
	float windRandomAngle = windAngleA + windAngleDelta * smoothstep(0.0, 1.0, windPeriodFrac);
	float2 windDir = float2(cos(windRandomAngle), sin(windRandomAngle));

	// Local direction jitter: every eddy/turbulence layer below used to travel along the exact same
	// single global windDir everywhere on the map, which is a big part of why the field read as
	// generic/mechanical -- real wind over open ground doesn't arrive from one clean global heading;
	// gusts locally lean a bit differently depending on terrain, obstacles, and their own turbulent
	// history. A slow, large-scale noise field rotates the *locally perceived* travel axis by up to
	// +-DIR_JITTER_MAX_ANGLE per region, reused below for both the eddies' own along-wind projection
	// and the local-turbulence scroll direction -- NOT for windDir itself, which stays the single
	// shared heading the eddies' marching positions (eddyPos below) are computed against, so eddies
	// still travel together as one coherent field; only how each texel *measures its own position*
	// relative to that shared axis varies by region, which is what actually produces the "different
	// spots roll diagonally at slightly different angles" look instead of perfectly parallel bands.
	static const float DIR_JITTER_NOISE_SCALE = 1.0 / 3500.0;
	static const float DIR_JITTER_ANIM_SPEED = 0.01;
	static const float DIR_JITTER_MAX_ANGLE = 0.6;  // radians, ~34 degrees
	float dirJitterNoise = Random::perlinNoise(float3(worldPos * DIR_JITTER_NOISE_SCALE, Time * DIR_JITTER_ANIM_SPEED), 0xD12EC7u);
	float dirJitterAngle = dirJitterNoise * DIR_JITTER_MAX_ANGLE;
	float dirJitterCos = cos(dirJitterAngle);
	float dirJitterSin = sin(dirJitterAngle);
	float2 localWaveDir = float2(windDir.x * dirJitterCos - windDir.y * dirJitterSin, windDir.x * dirJitterSin + windDir.y * dirJitterCos);

	// Real terrain slope along the wind axis was meant to bias the ground-floor pass further down
	// (the chain's floor measures each segment's height purely relative to its own root, which
	// reads as grass sinking into the hillside on a real slope) -- disabled permanently, not just
	// for testing: it caused tufts to visibly bounce, most likely because windDir jumps to a new
	// discrete heading every 2 game hours (see windRandomAngle above), which also jumps the sample
	// point (worldPos + windDir * distance) to a different, unrelated part of the heightmap at
	// that same moment, snapping the ground-floor bias to a new value out of nowhere. Kept as a
	// disabled constant (rather than removed) so the ground-floor pass below reproduces the exact
	// pre-slope-correction flat-ground formula -- see the TerrainCB/TerrainHeight bindings and
	// WindField::UpdateWindFieldTexture()'s terrain lookup, both still harmlessly computed and
	// bound each frame but no longer read by anything here.
	float terrainSlopePerUnit = 0.0;

	// Regional pace: a large-scale, slowly-drifting noise layer so gusts in different parts of
	// the map evolve at their own tempo -- some areas feel quick and choppy, others slow and
	// rolling -- instead of every gust everywhere pulsing at exactly the same fixed rate.
	static const float PACE_NOISE_SCALE = 1.0 / 6000.0;
	static const float PACE_ANIM_SPEED = 0.03;
	float paceNoise = Random::perlinNoise(float3(worldPos * PACE_NOISE_SCALE, Time * PACE_ANIM_SPEED), 0xC0FFEEu);
	float localPace = lerp(0.2, 3.2, saturate(paceNoise * 0.5 + 0.5));

	// Two octaves of scrolling Perlin noise: fine local turbulence riding on top of the traveling
	// eddies below -- real vortices aren't perfectly clean bands either, and this keeps the field
	// from looking like a mechanically uniform stripe as each eddy passes through.
	//
	// worldPos itself is offset along localWaveDir (the direction-jittered axis above, not the raw
	// global windDir) by TurbulenceTravelSpeed*Time -- not just advancing the noise's own time axis,
	// which only morphs the pattern in place like a lava lamp -- so this layer actually marches
	// across the field the same way the eddies below do, at its own regionally-varying angle, just
	// at its own independently tunable, typically smaller/faster scale: real wind shows several
	// traveling scales at once (a large slow swell and small fast ripples riding on top of it), not
	// one, and neither should march in lockstep along one single perfectly global direction.
	float2 turbulenceScroll = localWaveDir * Time * TurbulenceTravelSpeed;
	float2 scrolledWorldPos = worldPos - turbulenceScroll;
	float3 noiseCoord1 = float3(scrolledWorldPos * NOISE_SCALE, Time * ANIM_SPEED * localPace);
	float3 noiseCoord2 = float3(scrolledWorldPos * NOISE_SCALE * 2.7, Time * ANIM_SPEED * localPace * 1.6 + 100.0);

	float n1 = Random::perlinNoise(noiseCoord1);
	float n2 = Random::perlinNoise(noiseCoord2) * 0.5;

	// perlinNoise's nominal range is -1..1, but real dot-product gradient noise rarely swings
	// that far in practice -- averaged over two octaves, most values land in a fairly narrow
	// middle band. A gain pushes that band toward the 0/1 extremes so real gusts actually reach
	// a strong, clearly visible peak instead of topping out around "moderate".
	float raw = (n1 + n2) * 0.5;
	float localTurbulence = saturate(raw * 3.0 + 0.5);
	localTurbulence = pow(localTurbulence, 1.1);  // deliberately overshot -- strong gusts often, for calibration

	// Regional strength bias: a separate, even slower and larger-scale layer so whole areas can
	// feel like they're in a notably calmer or stormier spell than their neighbors, on top of the
	// fine-grained local variation above -- not every gust maxing out to the same ceiling.
	static const float STRENGTH_BIAS_SCALE = 1.0 / 10000.0;
	static const float STRENGTH_BIAS_SPEED = 0.015;
	float strengthBiasNoise = Random::perlinNoise(float3(worldPos * STRENGTH_BIAS_SCALE, Time * STRENGTH_BIAS_SPEED), 0xFEEDFACEu);
	float regionalStrength = lerp(0.25, 1.9, saturate(strengthBiasNoise * 0.5 + 0.5));

	// Regional eddy-width variation: EddyWidth used to be one single number applied to every eddy
	// everywhere, which -- on top of the perfectly even spacing below -- is the other big reason the
	// field read as generic: identical band width everywhere reads as one mechanically repeating
	// pattern no matter how much its *intensity* varies regionally. This multiplies EddyWidth by its
	// own slow spatial noise, at a different scale/seed from every other regional layer above, so
	// different areas can show tight fast-feeling ripples or broad soft swells side by side, matching
	// real footage of a windswept field (patches of visibly different wave character, not just
	// different brightness).
	static const float WIDTH_NOISE_SCALE = 1.0 / 4500.0;
	static const float WIDTH_ANIM_SPEED = 0.008;
	float widthNoise = Random::perlinNoise(float3(worldPos * WIDTH_NOISE_SCALE, Time * WIDTH_ANIM_SPEED), 0x5AFE5EEDu);
	float localWidthMultiplier = lerp(0.4, 2.2, saturate(widthNoise * 0.5 + 0.5));
	float localEddyWidth = EddyWidth * localWidthMultiplier;

	// Distance of this texel along the (regionally jittered) wave axis, and each eddy's current
	// along-wind position -- marching at a constant speed along the *shared* windDir (not
	// localWaveDir; see the direction-jitter comment above for why), given a fixed per-eddy spacing
	// offset (SPACING_JITTER below) instead of perfectly even spacing so the bands themselves don't
	// look mechanically ruler-spaced, and wrapping within one tile-length so a fresh eddy keeps
	// entering as the last one leaves.
	float alongWind = dot(worldPos, localWaveDir);
	float eddySpacing = WORLD_SIZE / EddyCount;
	float eddyForcing = 0.0;
	for (uint i = 0; i < EddyCount; i++) {
		// Fixed (not time-varying) per-eddy offset, up to ~35% of the even spacing either way --
		// real vortices don't form perfectly evenly spaced along a shear line, but once formed they
		// keep roughly their own spacing as they convect downwind together, so this is baked in per
		// eddy index rather than re-randomized every frame.
		uint spacingHash = Random::murmur3(uint3(i, 3, 0), 0xDEC0DE55u);
		float spacingJitter = (spacingHash / 4294967295.0 - 0.5) * eddySpacing * 0.7;
		float eddyPos = fmod(Time * EddyConvectionSpeed + i * eddySpacing + spacingJitter, WORLD_SIZE);
		float d = alongWind - eddyPos;
		d -= WORLD_SIZE * round(d / WORLD_SIZE);  // shortest signed distance on the wrapped axis
		// max, not +=: this texel cares about whichever eddy is currently closest/strongest, not
		// the arithmetic sum of every eddy's tail reaching it -- summing was the other half of the
		// "never really calms down" bug (see EDDY_WIDTH above), since two neighboring eddies' more
		// moderate tails could still add up to a saturated ~1.0 even between their two peaks.
		eddyForcing = max(eddyForcing, exp(-(d * d) / (2.0 * localEddyWidth * localEddyWidth)));
	}
	// A Gaussian is naturally flat-topped near its own peak (its slope only picks up well away
	// from center) -- since STIFFNESS_RISE easily keeps bend tracking target moment to moment,
	// that flat top showed up directly as bend visibly "parking" at max for a second or more while
	// an eddy's center passed by, instead of continuously moving. Raising eddyForcing to a power
	// steepens the falloff around the peak without changing its 0 or 1 endpoints, so the timing
	// each texel spends genuinely near its own local max shrinks.
	eddyForcing = pow(eddyForcing, EddySharpness);

	// The traveling eddies are the dominant, large-scale forcing (this is what actually reads as
	// a wave rolling through); local noise and the regional bias layers add texture and area-to-
	// area variety on top instead of replacing it.
	//
	// Real wind on a windy day is not "0% most of the time, spiking to 100% during a gust" -- there
	// is a steady prevailing breeze the grass leans into continuously, and gusts only push *further*
	// on top of that baseline lean, easing back down to the baseline afterward, never all the way to
	// perfectly upright. Without a floor here, target (and therefore bend) swung the whole 0..1
	// range on every single pass, reading as a field that's either dead calm or violently gusting
	// with nothing in between -- exactly what looked mechanical/binary rather than like a
	// continuously windswept field with gusts riding on top of it (reference: real windy-field
	// footage, which never shows fully upright, resting grass in a single frame).
	float target = WindBaseline + (1.0 - WindBaseline) * saturate(eddyForcing * (0.55 + 0.45 * localTurbulence) * regionalStrength);

	uint packed = WindField[dispatchThreadId.xy];
	float bend = f16tof32(packed & 0xFFFFu);
	float vel = f16tof32((packed >> 16) & 0xFFFFu);

	float dt = min(DeltaTime, 1.0 / 30.0);  // clamp so a frame hitch can't blow up the spring

	float diff = target - bend;
	// NOT just "diff > 0": once the underdamped fall spring overshoots rest and bend swings past
	// zero to the other side, target-bend flips positive again even though nothing new is
	// pushing -- that's the blade's own recoil continuing, not a fresh gust. Using diff's raw
	// sign alone misread that as "rising into a gust" and snapped the stiff, heavily-damped rise
	// spring back on, killing the swing dead the instant it crossed center instead of letting it
	// ring out -- which is exactly what read as mechanical rather than a whip's natural recoil.
	// Only treat it as a real rise when there's an actual gust (target meaningfully above zero)
	// still pulling bend up toward it; free oscillation around an at-rest target always uses the
	// soft, underdamped fall spring, regardless of which side of zero bend momentarily swings to.
	bool rising = diff > 0.0 && target > 0.02;
	float stiffness = rising ? StiffnessRise : StiffnessFall;
	float damping = rising ? DampingRise : DampingFall;

	float force = diff * stiffness - vel * damping;
	vel += force * dt;
	bend += vel * dt;

	WindField[dispatchThreadId.xy] = (f32tof16(bend) & 0xFFFFu) | ((f32tof16(vel) & 0xFFFFu) << 16);

	// Chain simulation: reads this texel's own CHAIN_SEGMENTS nodes back (each thread only ever
	// touches its own texel's chain, so this parallelizes exactly like the rest of this shader --
	// nothing here depends on a neighboring *texel's* chain, only on this one grid cell's history
	// over time), advances them one step, and writes them back. bend (just settled above) is this
	// step's wind forcing input -- the same physically-shared gust value driving the plain bend
	// spring also drives the chain, just spread unevenly across its nodes below.
	{
		float2 pos[CHAIN_SEGMENTS + 1];
		float2 prevPos[CHAIN_SEGMENTS + 1];
		pos[0] = float2(0.0, 0.0);
		prevPos[0] = float2(0.0, 0.0);
		for (uint j = 1; j <= CHAIN_SEGMENTS; j++) {
			uint2 packed2 = ChainField[uint3(dispatchThreadId.xy, j - 1)];
			pos[j] = float2(f16tof32(packed2.x & 0xFFFFu), f16tof32(packed2.y & 0xFFFFu));
			prevPos[j] = float2(f16tof32((packed2.x >> 16) & 0xFFFFu), f16tof32((packed2.y >> 16) & 0xFFFFu));
		}

		// Verlet integration: wind pushes harder on nodes further up the blade (0.25 minimum even
		// at the base, same reasoning as the reference sim -- a real blade isn't perfectly rigid
		// right at the ground either), each node's velocity is implicit in how far it moved since
		// last step (no separately stored velocity needed).
		float windAccel = ChainWindAccelScale * bend;
		for (uint j = 1; j <= CHAIN_SEGMENTS; j++) {
			float frac = float(j) / CHAIN_SEGMENTS;
			float ax = windAccel * (0.25 + frac);
			float2 v = (pos[j] - prevPos[j]) * ChainDamping;
			prevPos[j] = pos[j];
			pos[j] += v + float2(ax, 0.0) * dt * dt;
		}
		pos[0] = float2(0.0, 0.0);

		// Bending relax: each node eases toward continuing straight from the segment below it,
		// with stiffness falling off toward the tip (root resists turning more than the tip does)
		// -- this is what keeps the chain rod-like instead of a loose bead string, without removing
		// its ability to show a real S while a change is still propagating up it.
		for (uint j = 1; j <= CHAIN_SEGMENTS; j++) {
			float2 dir;
			if (j == 1) {
				dir = float2(0.0, 1.0);
			} else {
				dir = pos[j - 1] - pos[j - 2];
				float dl = max(1e-4, length(dir));
				dir /= dl;
			}
			float2 targetPos = pos[j - 1] + dir * CHAIN_SEG_LEN;
			float s = ChainStiffness * (0.30 * (1.0 - float(j - 1) / CHAIN_SEGMENTS) + 0.06);
			pos[j] += (targetPos - pos[j]) * s;
		}

		// Length preservation (a few relaxation passes, same trick as the reference sim) --
		// without this the chain would stretch under strong wind instead of bending.
		for (uint it = 0; it < 3; it++) {
			for (uint j = 1; j <= CHAIN_SEGMENTS; j++) {
				float2 d = pos[j] - pos[j - 1];
				float dist = max(1e-4, length(d));
				float diff2 = (dist - CHAIN_SEG_LEN) / dist;
				if (j == 1) {
					pos[j] -= d * diff2;
				} else {
					float2 half2 = d * diff2 * 0.5;
					pos[j - 1] += half2;
					pos[j] -= half2;
				}
			}
			pos[0] = float2(0.0, 0.0);
		}

		// Never let the chain fold back down through the ground: nothing above stops a node's
		// height from dipping below the one under it (or below the root) if the chain overshoots
		// hard enough. A real blade bends sideways a lot, but its height profile from root to tip
		// only ever grows -- the ground itself, and the blade's own structure, physically prevent
		// it from folding back down on itself. Enforced last, after length preservation, so it's
		// the final word on each node's height regardless of what the earlier passes computed.
		//
		// The floor per segment used to be a bare 0.05*CHAIN_SEG_LEN -- technically nonzero, but
		// that only rules out a segment going *literally* past horizontal (up to ~87 degrees from
		// vertical was still allowed). Our spring is deliberately very underdamped (see
		// STIFFNESS_FALL/DAMPING_FALL above) specifically so it overshoots and rings, and that
		// overshoot was routinely swinging individual segments close enough to horizontal to read
		// as the blade lying flat in the dirt and the tip sweeping "through" the ground during the
		// motion, not just resting there. Raised to keep every segment within MAX_SEGMENT_ANGLE of
		// vertical even at the peak of an overshoot, while still allowing a strong, clearly-more-
		// bent-than-rest lean during a real gust.
		//
		// Root-to-tip taper instead of a uniform ceiling: physically the base of a real blade is
		// its stiffest, least flexible part, so it shouldn't swing anywhere near as far as the
		// rest of the chain -- and as a side effect, a root that can barely lean at all can't drag
		// the segments built on top of it down into the ground either, tightening up the "chain
		// folds underground" failure mode at its source instead of just capping every segment
		// equally. Also what keeps the chain's own extent bounded under strong wind in the first
		// place, not just what keeps it looking natural near the ground.
		// Root angle tightened from an earlier 30 degrees: the user's sketch made the actual
		// requirement clear -- it's not really about matching terrain slope, it's that when many
		// neighboring blades' roots all lean the same way under wind at once, gaps open up
		// *between* their root positions even at a fairly modest shared lean angle. Keeping every
		// blade's own base close to vertical means there's always something green standing near
		// each blade's actual root, regardless of how far the rest of the chain bends over.
		float maxRootAngle = MaxRootAngleDeg * (Math::PI / 180.0);
		float maxTipAngle = MaxTipAngleDeg * (Math::PI / 180.0);
		for (uint m = 1; m <= CHAIN_SEGMENTS; m++) {
			float frac = float(m) / CHAIN_SEGMENTS;
			// 1.0/AngleTaperCurve, not AngleTaperCurve directly: pow(x, k) for k<1 actually rises
			// toward 1 almost immediately for small x (e.g. pow(0.083, 0.05) = 0.88 -- already 88% of
			// the way to the tip angle at just the first of 12 segments), the OPPOSITE of "curve<1
			// keeps most of the chain near the root angle" this was meant to do -- confirmed as a
			// real bug, not just a UI issue, when the root-angle slider turned out to have no visible
			// effect at the live-tuned curve=0.05: with the un-inverted exponent, every segment
			// already sat in a narrow band near the tip angle regardless of what the root angle was
			// set to. Inverting the exponent here (curve<1 -> exponent>1 -> pow(x,exponent) actually
			// stays near 0 longest, i.e. near the root angle, opening up only right at the tip) makes
			// the formula match what it always claimed to do, and the Wind Field Lab tool's own JS
			// port.
			float maxAngle = maxRootAngle + (maxTipAngle - maxRootAngle) * pow(frac, 1.0 / max(AngleTaperCurve, 0.001));
			float minYFraction = cos(maxAngle);
			// Real terrain's own height change across this segment's horizontal displacement
			// (terrainSlopePerUnit, computed once per texel above) -- negative when leaning
			// downhill (loosens the floor to match the real slope instead of clamping against a
			// flat plane the blade should already be well below), positive uphill (tightens it).
			// Zero when TerrainValid is 0, reproducing the original flat-ground formula exactly.
			float terrainDelta = terrainSlopePerUnit * (pos[m].x - pos[m - 1].x);
			pos[m].y = max(pos[m].y, pos[m - 1].y + minYFraction * CHAIN_SEG_LEN + terrainDelta);
		}

		for (uint k = 1; k <= CHAIN_SEGMENTS; k++) {
			uint packedX = (f32tof16(pos[k].x) & 0xFFFFu) | ((f32tof16(prevPos[k].x) & 0xFFFFu) << 16);
			uint packedY = (f32tof16(pos[k].y) & 0xFFFFu) | ((f32tof16(prevPos[k].y) & 0xFFFFu) << 16);
			ChainField[uint3(dispatchThreadId.xy, k - 1)] = uint2(packedX, packedY);
		}
	}

	// |bend velocity| was tried here first and was wrong: it measures how fast the *response* is
	// changing, not how hard the wind is actually blowing. Under sustained strong wind the spring
	// catches up and velocity settles near zero even though the wind force itself is still high,
	// which silenced tip flutter exactly while the blade sat at a strong, steady bend -- the
	// opposite of real turbulent buffeting, which keeps exciting the tip for as long as the wind
	// stays strong, not just during the moment bend is changing. The raw forcing signal itself is
	// the right driver: present whenever the wind is genuinely strong, gone when it's calm,
	// regardless of whether the main bend has caught up to it yet.
	//
	// Floored, not left to hit true zero between gusts: a real blade never goes perfectly inert
	// even in still air (residual elasticity, tiny ambient currents), and with bend's own
	// oscillation fully dying out within a couple seconds (see STIFFNESS_FALL/DAMPING_FALL above),
	// zero flutter on top of that meant several dead-still seconds between passes with *no* motion
	// anywhere -- exactly the frozen look between gusts. This keeps a small tip wobble alive at all
	// times so the blade never fully stops moving, without meaningfully brightening real gusts
	// (target already reaches all the way to 1.0 there, this floor only matters near the bottom).
	static const float AMBIENT_FLUTTER_FLOOR = 0.50;
	FlutterEnergy[dispatchThreadId.xy] = max(target, AMBIENT_FLUTTER_FLOOR);
}
