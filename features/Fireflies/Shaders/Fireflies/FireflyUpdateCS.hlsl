#include "Common/Math.hlsli"
#include "Common/Random.hlsli"

cbuffer PerFrameCB : register(b0)
{
	float Time;
	float DeltaTime;
	// 0..1, smoothstep-eased across the dusk/dawn window (see Fireflies.cpp's
	// ComputeNightFactor()) -- 0 means "don't respawn, let existing particles finish their
	// current life and go dormant" rather than an abrupt pop when day breaks.
	float NightFactor;
	// How many of the uploaded Anchors slots are actually valid this frame -- not the buffer
	// size (MAX_ANCHORS), same "count separate from fixed buffer size" pattern
	// PineNeedleUpdateCS.hlsl's EmitterCount already uses. 0 means "no known grass nearby yet".
	uint AnchorCount;
	// How many of the NUM_PARTICLES buffer slots are allowed to respawn -- see
	// Fireflies.h's Settings::ActiveFireflyCount. Indices at or beyond this stay permanently
	// dormant (age == lifetime == 0, invisible), which is what lets density be a live slider
	// instead of a buffer-size (rebuild-needing) constant.
	uint ActiveCount;
	float pad0;
	float pad1;
	float pad2;
}

// One entry per real grass-covered point found by Fireflies::RescanGrassAnchors() (CPU side) --
// only the first AnchorCount entries are valid; trailing slots up to MAX_ANCHORS are zeroed
// padding. .position.z is REAL ground height (from RE::TES::GetLandHeight), not a heightmap
// texture decode -- this is what keeps fireflies grounded correctly even when the player is
// looking down into a valley/forest from a distant hillside. With AnchorCount == 0 (no grass
// found nearby yet, or genuinely grass-free surroundings), every particle just stays parked
// dormant below instead of spawning anywhere -- same "no emitters, no spawn" contract
// PineNeedleUpdateCS.hlsl already uses for tree emitters.
struct Anchor
{
	float3 position;
	float pad0;
};
StructuredBuffer<Anchor> Anchors : register(t0);

// Must byte-match Fireflies.h's (and FireflyVS.hlsl's) Particle struct exactly -- StructuredBuffer
// layout has no reflection or automatic padding. No stored velocity: position is computed fresh
// each frame in the vertex shader as spawnCenter + a small wander offset derived from seed/Time,
// so this compute shader's job is respawn bookkeeping only (age, spawnCenter.xy drift, re-rolling
// a dead particle).
struct Particle
{
	// .xy is the horizontal wander anchor (drifts below). .z is the REAL ground height at spawn
	// time (copied from the Anchor this particle spawned near), held fixed for the particle's
	// whole lifetime -- not re-sampled every frame, same accepted staleness tradeoff the earlier
	// player-relative version already had.
	float3 spawnCenter;
	float seed;
	float age;
	float lifetime;
	float brightnessScale;
	// Fixed hover height above spawnCenter.z (real ground), rolled once at spawn (~20-90 units).
	float heightOffset;
};
RWStructuredBuffer<Particle> Particles : register(u0);

static const uint NUM_PARTICLES = 8000;  // must match Fireflies.h's kNumParticles
static const uint MAX_ANCHORS = 512;     // must match Fireflies.h's kMaxGrassAnchors

static const float LIFETIME_MIN = 35.0;
static const float LIFETIME_MAX = 90.0;

// Height band above real ground a firefly hovers at -- ~70 world units per meter in Skyrim, so
// this is roughly 0.3-1.3m off the ground.
static const float SPAWN_HEIGHT_MIN = 20.0;
static const float SPAWN_HEIGHT_MAX = 90.0;

// Horizontal scatter around a single grass anchor -- several fireflies share each anchor (NUM_
// PARTICLES / MAX_ANCHORS on average, ~16 with the current counts), so this spreads them into a
// loose swarm instead of stacking them all at the exact same point.
static const float ANCHOR_JITTER_RADIUS = 400.0;

static const float BRIGHTNESS_MIN = 0.7;
static const float BRIGHTNESS_MAX = 1.3;

// How fast a particle's own wander *center* itself slowly walks, independent of the faster
// small-amplitude oscillation FireflyVS.hlsl layers on top -- without this a firefly would just
// circle the same tiny spot for its whole 35-90s lifetime, which reads as tethered, not wandering.
static const float DRIFT_SPEED = 12.0;  // world units/second
static const float DRIFT_TURN_RATE = 0.15;  // radians/second the drift direction itself curves

[numthreads(64, 1, 1)] void main(uint3 dispatchThreadId
								  : SV_DispatchThreadID) {
	uint index = dispatchThreadId.x;
	if (index >= NUM_PARTICLES)
		return;

	Particle p = Particles[index];
	float dt = min(DeltaTime, 1.0 / 30.0);  // clamp so a frame hitch can't blow up the drift step

	bool dead = p.age >= p.lifetime;

	if (dead) {
		if (NightFactor <= 0.0 || AnchorCount == 0 || index >= ActiveCount) {
			// Daytime/indoors, no known grass nearby yet, or beyond the currently active density
			// (see ActiveCount above) -- leave the particle parked dormant (age == lifetime == 0)
			// rather than reviving it with nowhere appropriate to glow. Re-checked every dispatch
			// as night falls, the player steps outside, the grass anchor cache fills in, or the
			// density slider changes.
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
		// Horizontal jitter only -- a's own .z (real ground height at the anchor) is reused
		// unmodified for the jittered point too. A few hundred units of horizontal offset won't
		// meaningfully change real terrain height, and this avoids a second per-particle height
		// query.
		p.spawnCenter = float3(a.position.xy + jitter, a.position.z);
		p.heightOffset = lerp(SPAWN_HEIGHT_MIN, SPAWN_HEIGHT_MAX, heightT);
		// Salted differently from the spawn hashes above so wander phase/flash timing don't
		// correlate with spawn position.
		uint hSeed = Random::murmur3(uint3(index, asuint(Time), 6), 0x9E3779B9u ^ 0x85EBCA6Bu);
		p.seed = (hSeed / 4294967295.0) * 1000.0;
		p.lifetime = lerp(LIFETIME_MIN, LIFETIME_MAX, lifeT);
		p.age = 0.0;
		p.brightnessScale = lerp(BRIGHTNESS_MIN, BRIGHTNESS_MAX, brightnessT);

		Particles[index] = p;
		return;
	}

	p.age += dt;

	// Slow drift of the wander center itself, direction gently curving over time (own hash so it
	// doesn't sync with the faster oscillation in FireflyVS.hlsl) -- gives a genuine meandering
	// walk across an area instead of circling one fixed point.
	float driftAngle = p.seed + Time * DRIFT_TURN_RATE;
	p.spawnCenter.xy += float2(cos(driftAngle), sin(driftAngle)) * DRIFT_SPEED * dt;

	Particles[index] = p;
}
