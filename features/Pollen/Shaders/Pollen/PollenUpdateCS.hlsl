#include "Common/Math.hlsli"
#include "Common/Random.hlsli"
#include "WindField\\WindField.hlsli"

cbuffer PerFrameCB : register(b0)
{
	float Time;
	float DeltaTime;
	// In-game hours elapsed -- drives the prevailing wind direction's discrete random changes,
	// same derivation PineNeedleUpdateCS.hlsl already uses.
	float GameHoursPassed;
	// How many of the uploaded Anchors slots are actually valid this frame -- see
	// FireflyUpdateCS.hlsl's identical field for the full rationale.
	uint AnchorCount;
	// How many of the NUM_PARTICLES buffer slots are allowed to respawn -- already scaled by the
	// day/night factor on the CPU side (see Pollen::UpdateParticles), unlike Fireflies' ActiveCount
	// which is the raw slider value.
	uint ActiveCount;
	float pad0;
	float pad1;
	float pad2;
}

// One entry per real grass-covered point found by Pollen::RescanGrassAnchors() (CPU side) -- only
// the first AnchorCount entries are valid. .position.z is REAL ground height (from
// RE::TES::GetLandHeight), same pattern FireflyUpdateCS.hlsl already uses.
struct Anchor
{
	float3 position;
	float pad0;
};
StructuredBuffer<Anchor> Anchors : register(t0);

// Must byte-match Pollen.h's (and PollenVS.hlsl's) Particle struct exactly -- StructuredBuffer
// layout has no reflection or automatic padding. Unlike Fireflies (spawnCenter nudged by small
// visual-only noise), pollen has a real simulated position/velocity integrated against the wind.
struct Particle
{
	float3 position;
	float3 velocity;
	// Per-particle hash seed, rolled once at spawn -- drives the small perpendicular wander noise
	// layered on top of the wind drift, and the flash-free but still per-particle brightness/size
	// variance consumed in PollenVS.hlsl.
	float seed;
	float age;
	float lifetime;
	// Per-particle peak-brightness variance, rolled once at spawn (~0.7-1.3).
	float brightnessScale;
	// Real ground height at the grass anchor this particle spawned near, plus a fixed hover
	// offset above it, baked together at spawn time -- the alive branch below spring-pulls
	// vertical velocity back toward this height rather than letting position.z drift arbitrarily
	// far from the grass over a long lifetime.
	float hoverHeight;
	float pad0;
};
RWStructuredBuffer<Particle> Particles : register(u0);

static const uint NUM_PARTICLES = 4000;  // must match Pollen.h's kNumParticles
static const uint MAX_ANCHORS = 256;     // must match Pollen.h's kMaxGrassAnchors

static const float LIFETIME_MIN = 15.0;
static const float LIFETIME_MAX = 35.0;

// Height band above real ground pollen hovers at -- lower than Fireflies' 20-90, pollen should
// read as closer to the grass blades themselves.
static const float SPAWN_HEIGHT_MIN = 10.0;
static const float SPAWN_HEIGHT_MAX = 40.0;

// Horizontal scatter around a single grass anchor -- several particles share each anchor.
static const float ANCHOR_JITTER_RADIUS = 300.0;

static const float BRIGHTNESS_MIN = 0.7;
static const float BRIGHTNESS_MAX = 1.3;

// Wind coupling -- the *stable* clamped-lerp-toward-a-target pattern PineNeedleUpdateCS.hlsl's
// drag term settled on after a real instability with the earlier force-based version (see that
// file's comments): a force-based drag term overshot every step at Skyrim's ~70-units/meter
// scale. A saturate()-clamped blend toward the wind velocity can approach it but never pass it,
// so it's stable regardless of scale/dt -- do not reintroduce the force-based form here.
static const float WIND_ACCEL_SCALE = 90.0;
static const float DRAG_SCALE = 1.2;
static const float VELOCITY_DAMPING = 0.98;
// How strongly vertical velocity is pulled back toward this particle's own hoverHeight -- a
// simple proportional spring (target velocity proportional to how far off height it currently
// is), not a hard clamp, so it still bobs naturally rather than snapping to an exact plane.
static const float HEIGHT_SPRING_RATE = 0.6;
static const float MAX_SPEED = 260.0;

// Small perpendicular wander layered on top of the wind target so identical particles riding the
// same gust don't all trace the exact same path -- salted by seed, low frequency so it reads as
// gentle meandering rather than jitter.
static const float WANDER_ACCEL = 40.0;

static const float kWindChangeIntervalHours = 2.0;

[numthreads(64, 1, 1)] void main(uint3 dispatchThreadId
								  : SV_DispatchThreadID) {
	uint index = dispatchThreadId.x;
	if (index >= NUM_PARTICLES)
		return;

	Particle p = Particles[index];
	float dt = min(DeltaTime, 1.0 / 30.0);  // clamp so a frame hitch can't blow up integration

	bool dead = p.age >= p.lifetime;

	if (dead) {
		if (AnchorCount == 0 || index >= ActiveCount) {
			// No known grass nearby yet, or beyond the currently active (day/night-scaled)
			// density -- leave the particle parked dormant (age == lifetime == 0) rather than
			// reviving it with nowhere appropriate to spawn.
			p.age = 0.0;
			p.lifetime = 0.0;
			Particles[index] = p;
			return;
		}

		uint h0 = Random::murmur3(uint3(index, asuint(Time), 0), 0x9E3779B9u);
		uint h1 = Random::murmur3(uint3(index, asuint(Time), 1), 0x85EBCA6Bu);
		uint h2 = Random::murmur3(uint3(index, asuint(Time), 2), 0xC2B2AE35u);
		uint h3 = Random::murmur3(uint3(index, asuint(Time), 3), 0x27D4EB2Fu);
		uint h4 = Random::murmur3(uint3(index, asuint(Time), 4), 0x165667B1u);
		uint h5 = Random::murmur3(uint3(index, asuint(Time), 5), 0x9E3779B9u ^ 0x85EBCA6Bu);

		uint anchorPick = h0 % AnchorCount;
		Anchor a = Anchors[anchorPick];

		float angle = (h1 / 4294967295.0) * Math::TAU;
		// sqrt() so jitter points sample uniformly over the disk *area*, not clumped near the
		// anchor's exact center.
		float radius = sqrt(h5 / 4294967295.0) * ANCHOR_JITTER_RADIUS;
		float heightT = h2 / 4294967295.0;
		float lifeT = h3 / 4294967295.0;
		float brightnessT = h4 / 4294967295.0;

		float2 jitter = float2(cos(angle), sin(angle)) * radius;
		float hoverOffset = lerp(SPAWN_HEIGHT_MIN, SPAWN_HEIGHT_MAX, heightT);

		p.position = float3(a.position.xy + jitter, a.position.z + hoverOffset);
		p.velocity = float3(0.0, 0.0, 0.0);
		p.hoverHeight = a.position.z + hoverOffset;

		// Salted differently from the spawn hashes above so wander phase doesn't correlate with
		// spawn position.
		uint hSeed = Random::murmur3(uint3(index, asuint(Time), 6), 0x9E3779B9u ^ 0x85EBCA6Bu);
		p.seed = (hSeed / 4294967295.0) * 1000.0;
		p.lifetime = lerp(LIFETIME_MIN, LIFETIME_MAX, lifeT);
		p.age = 0.0;
		p.brightnessScale = lerp(BRIGHTNESS_MIN, BRIGHTNESS_MAX, brightnessT);

		Particles[index] = p;
		return;
	}

	// Prevailing wind direction -- same discrete-random-change-tied-to-game-time derivation
	// PineNeedleUpdateCS.hlsl/WindFieldUpdateCS.hlsl already use, so pollen drifts the same
	// direction the grass/needles around it are reacting to, not an independent random gust.
	uint windPeriodIndex = (uint)floor(GameHoursPassed / kWindChangeIntervalHours);
	uint windHash = Random::murmur3(uint3(windPeriodIndex, 0, 0), 0xA5A5A5A5u);
	float windRandomAngle = (windHash / 4294967295.0) * Math::TAU;
	float2 windDir = float2(cos(windRandomAngle), sin(windRandomAngle));

	float bend = WindField::SampleBend(p.position.xy);

	float wanderAngle = p.seed + Time * 0.3;
	float2 wander = float2(cos(wanderAngle), sin(wanderAngle)) * WANDER_ACCEL;

	// Vertical target: spring back toward this particle's own hoverHeight (real ground + spawn
	// offset) rather than a constant fall/rise term -- keeps pollen loosely at grass height over
	// its whole lifetime instead of drifting arbitrarily far up or down as it travels.
	float heightError = p.hoverHeight - p.position.z;
	float3 windTarget = float3(windDir * WIND_ACCEL_SCALE * bend + wander, heightError * HEIGHT_SPRING_RATE);

	float dragBlend = saturate(DRAG_SCALE * dt);
	p.velocity = lerp(p.velocity, windTarget, dragBlend);
	p.velocity *= VELOCITY_DAMPING;

	float speed = length(p.velocity);
	if (speed > MAX_SPEED)
		p.velocity *= MAX_SPEED / speed;

	p.position += p.velocity * dt;
	p.age += dt;

	Particles[index] = p;
}
