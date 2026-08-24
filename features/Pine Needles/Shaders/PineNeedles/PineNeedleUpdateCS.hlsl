#include "Common/Math.hlsli"
#include "Common/Random.hlsli"
#include "WindField\\WindField.hlsli"

cbuffer PerFrameCB : register(b0)
{
	float Time;
	float DeltaTime;
	float GameHoursPassed;
	uint EmitterCount;
}

// One entry per nearby pine tree found by PineNeedles::RescanEmitters (CPU side) -- only the
// first EmitterCount entries are valid; trailing slots up to MAX_EMITTERS are zeroed padding.
// This is what keeps needles tree-bound instead of a global weather effect: with EmitterCount
// == 0 (no pine trees nearby -- verified in Phase 1 to correctly read zero in cities and above
// the tree line), every particle just stays parked at rest below instead of spawning anywhere.
struct Emitter
{
	float3 position;
	float radius;
};
StructuredBuffer<Emitter> Emitters : register(t0);

// Must byte-match PineNeedles.h's (and PineNeedleVS.hlsl's) Particle struct exactly --
// StructuredBuffer layout has no reflection or automatic padding, so all three have to agree by
// construction.
struct Particle
{
	float3 position;
	float3 velocity;
	float3 basisU;
	float3 basisV;
	float3 rotAxis;
	float age;
	float lifetime;
	float omega;
	uint emitterIndex;
	float scale;
	float groundState;
	// Which of the 4 real needle sprite texture array slices this particle renders with (see
	// PineNeedleVS.hlsl/PineNeedlePS.hlsl), rolled once at spawn below. Repurposed from a
	// previously-unused pad float, same byte slot -- no struct-size change.
	float textureVariant;
	float pad1;
	float pad2;
};
RWStructuredBuffer<Particle> Particles : register(u0);

static const uint NUM_PARTICLES = 2000;  // must match PineNeedles.h's kNumParticles
static const uint MAX_EMITTERS = 48;     // must match PineNeedles.h's kMaxEmitters

// Canopy spawn span above each emitter's ground position -- real per-tree bounds/canopy-height
// introspection is still out of scope (see plan), but the spawn volume is now shaped roughly
// like a conifer's silhouette instead of a flat cylindrical band: near-zero horizontal spread
// right at the bare trunk, widening over the lower third, then gently tapering back in toward
// the treetop, rather than a fixed-radius disk at every height. SPAWN_HEIGHT_MIN/MAX widened
// from an earlier flat 100-450 band to cover more of a typical tree's vertical extent -- both
// the range and the taper shape are guesses to refine in-game, not measured from the actual
// tree meshes.
static const float SPAWN_HEIGHT_MIN = 60.0;
static const float SPAWN_HEIGHT_MAX = 900.0;
static const float SPAWN_RADIUS = 250.0;  // horizontal scatter at the widest point of the canopy

static const float LIFETIME_MIN = 8.0;
static const float LIFETIME_MAX = 20.0;

// Per-particle size multiplier range -- also the mass proxy for the wind/gravity coupling below.
static const float SCALE_MIN = 0.6;
static const float SCALE_MAX = 1.4;

static const float GRAVITY = -50.0;  // downward accel, world units/s^2
// How hard a fully-gusting patch of wind (WindField::SampleBend == 1) pushes a needle -- needles
// are far lighter than a grass blade's own mass-normalized response, so this reads much stronger
// per unit of "bend" than the grass's own CHAIN_WIND_ACCEL_SCALE.
static const float WIND_ACCEL_SCALE = 220.0;

// Needle aerodynamics: ported from a reference Verlet/force-based needle simulation (see the
// plan) rather than treating the needle as a simple drag-only particle. A flat needle catches
// much more force face-on to the relative wind than edge-on -- that's what produces the
// characteristic tumble/flash instead of a needle just drifting like a dust mote. `pf` is that
// pressure force (proportional to nc*|nc| so it's signed but grows with the square of how
// face-on the needle sits); `kd` is ordinary velocity-relative drag.
static const float PRESSURE_SCALE = 0.9;
static const float DRAG_SCALE = 1.0;
static const float VELOCITY_DAMPING = 0.985;
static const float MAX_SPEED = 900.0;

// Angular velocity: gains energy from how face-on the needle sits to the relative wind (a real
// needle picks up spin fastest when it's broadside to the airflow) plus a turbulence term so it
// never settles into perfectly smooth rotation, damped each step, and clamped so a strong gust
// can't spin a needle into an unreadable blur. Originally tuned much hotter (WIND_COUPLE 0.55,
// TURBULENCE 2.0, DAMPING 0.99, MAX 9.0) which read as the needle continuously cartwheeling
// through full rotations (a real needle wide-swinging tip tracing a big circle every ~0.7s) --
// user feedback + sketch wanted a small in-place wobble instead, so both the driving terms and
// the max are cut roughly 5-8x and damping is much stronger (settles fast between gusts instead
// of coasting) so the needle mostly holds its orientation and just wobbles around it.
static const float OMEGA_WIND_COUPLE = 0.12;
static const float OMEGA_TURBULENCE = 0.3;
static const float OMEGA_DAMPING = 0.95;
static const float OMEGA_MAX = 1.2;
// How fast the tumble axis itself drifts -- a needle that only ever spun around one fixed axis
// reads as mechanical; real tumbling wanders which way it's spinning too.
static const float AXIS_DRIFT_RATE = 0.06;

// p.groundState is currently unused/reserved: an earlier pass added a stuck/wander/hop ground
// behavior state machine here, but it didn't read right in-game and was reverted. The field is
// left in the struct (always 0, see the respawn branch below) rather than resized back out, to
// avoid another struct-layout change/full game restart for no functional gain -- revisit if
// ground behavior comes back later.

// Real airborne trajectories aren't a flat "beam" at roughly constant height -- over a needle's
// flight it settles into a real downward path too, heavier/bigger needles settling faster than
// light ones (same p.scale mass proxy used everywhere else). TERMINAL_FALL_SPEED_BASE is the
// downward speed component folded into the drag target below (see `wind`'s .z), not a separate
// force -- so a needle's vertical motion converges toward "falling at its own terminal speed"
// instead of the horizontal-only wind target fighting gravity back toward level flight.
static const float TERMINAL_FALL_SPEED_BASE = -70.0;

// Rodrigues' rotation formula: rotates v by angle ang around unit axis k.
float3 RotateAroundAxis(float3 v, float3 k, float ang)
{
	float c = cos(ang);
	float s = sin(ang);
	return v * c + cross(k, v) * s + k * dot(k, v) * (1.0 - c);
}

[numthreads(64, 1, 1)] void main(uint3 dispatchThreadId
								  : SV_DispatchThreadID) {
	uint index = dispatchThreadId.x;
	if (index >= NUM_PARTICLES)
		return;

	Particle p = Particles[index];
	float dt = min(DeltaTime, 1.0 / 30.0);  // clamp so a frame hitch can't blow up integration

	bool dead = p.age >= p.lifetime;

	if (dead) {
		if (EmitterCount == 0) {
			// No pine trees nearby right now -- leave the particle parked at rest (age ==
			// lifetime == 0 keeps it flagged dead) rather than reviving it with nowhere
			// appropriate to spawn. Re-checked every dispatch as emitters come and go.
			p.age = 0.0;
			p.lifetime = 0.0;
			p.velocity = float3(0.0, 0.0, 0.0);
			Particles[index] = p;
			return;
		}

		// Independent hashes (index + Time, salted differently each time) rather than one hash
		// reused for multiple purposes -- reusing one value for emitter pick, spawn angle, spawn
		// radius, lifetime, and initial orientation would correlate them (e.g. every particle at
		// a given angle always getting the same lifetime), which reads as patterned instead of
		// random.
		uint h0 = Random::murmur3(uint3(index, asuint(Time), 0), 0x9E3779B9u);
		uint h1 = Random::murmur3(uint3(index, asuint(Time), 1), 0x85EBCA6Bu);
		uint h2 = Random::murmur3(uint3(index, asuint(Time), 2), 0xC2B2AE35u);
		uint h3 = Random::murmur3(uint3(index, asuint(Time), 3), 0x27D4EB2Fu);
		uint h4 = Random::murmur3(uint3(index, asuint(Time), 4), 0x165667B1u);
		uint h5 = Random::murmur3(uint3(index, asuint(Time), 5), 0x9E3779B9u ^ 0x85EBCA6Bu);
		uint h6 = Random::murmur3(uint3(index, asuint(Time), 6), 0xC2B2AE35u ^ 0x27D4EB2Fu);
		uint h7 = Random::murmur3(uint3(index, asuint(Time), 7), 0x165667B1u ^ 0x85EBCA6Bu);
		uint h8 = Random::murmur3(uint3(index, asuint(Time), 8), 0xA5A5A5A5u);

		uint emitterPick = h0 % EmitterCount;
		Emitter e = Emitters[emitterPick];

		float angle = (h1 / 4294967295.0) * Math::TAU;
		float heightT = h3 / 4294967295.0;
		float lifeT = h4 / 4294967295.0;
		float scaleT = h7 / 4294967295.0;

		// Canopy silhouette profile: near-zero right at the bare trunk, widening over the lower
		// third, then tapering back in toward the treetop -- see the plan/SPAWN_HEIGHT comment.
		float canopyProfile = saturate(heightT / 0.3) * (1.0 - heightT * 0.6);
		// sqrt() so points sample uniformly over the disk area at each height, not clumped near
		// the trunk.
		float radius = sqrt(h2 / 4294967295.0) * SPAWN_RADIUS * canopyProfile;

		float3 offset = float3(cos(angle) * radius, sin(angle) * radius, 0.0);

		p.position = e.position + offset + float3(0.0, 0.0, lerp(SPAWN_HEIGHT_MIN, SPAWN_HEIGHT_MAX, heightT));
		p.velocity = float3(0.0, 0.0, 0.0);

		// Random initial orientation: basisU/basisV start as an arbitrary orthonormal pair so
		// needles don't all spawn facing the same way.
		float3 randDir = normalize(float3(h5 / 4294967295.0 - 0.5, h6 / 4294967295.0 - 0.5, (h5 ^ h6) / 4294967295.0 - 0.5) + 1e-4);
		float3 arbitrary = abs(randDir.z) < 0.9 ? float3(0, 0, 1) : float3(1, 0, 0);
		p.basisU = randDir;
		p.basisV = normalize(cross(randDir, arbitrary));
		p.rotAxis = normalize(cross(p.basisU, p.basisV) + float3(1e-4, 0, 0));
		p.omega = (h6 / 4294967295.0 * 2.0 - 1.0) * 3.0;

		p.lifetime = lerp(LIFETIME_MIN, LIFETIME_MAX, lifeT);
		p.age = 0.0;
		p.emitterIndex = emitterPick;
		p.scale = lerp(SCALE_MIN, SCALE_MAX, scaleT);
		p.groundState = 0.0;  // airborne
		p.textureVariant = (float)(h8 % 4);

		Particles[index] = p;
		return;
	}

	// Alive: force-based integration (never direct position-setting) -- gravity, needle
	// aerodynamics (pressure + drag), and the SAME wind gust field driving the grass
	// (WindField::SampleBend), pushed along the SAME prevailing wind direction
	// RunGrass.hlsl/WindFieldUpdateCS.hlsl derive independently from GameHoursPassed -- see
	// WindFieldUpdateCS.hlsl's own comment on why this is re-derived locally rather than passed
	// in. A needle reacting to a different gust pattern than the grass right under it would look
	// wrong even if each looked fine in isolation.
	const float kWindChangeIntervalHours = 2.0;
	uint windPeriodIndex = (uint)floor(GameHoursPassed / kWindChangeIntervalHours);
	uint windHash = Random::murmur3(uint3(windPeriodIndex, 0, 0), 0xA5A5A5A5u);
	float windRandomAngle = (windHash / 4294967295.0) * Math::TAU;
	float2 windDir = float2(cos(windRandomAngle), sin(windRandomAngle));

	float bend = WindField::SampleBend(p.position.xy);
	// The drag term below blends velocity toward this target every step. If the target's vertical
	// component were 0 (as it was before), drag would actively cancel out whatever downward
	// velocity gravity had just added -- that's what produced the "flat beam" trajectory instead
	// of a real descent: sp (dominated by the ~220 units/s horizontal wind target) kept dragBlend
	// close to 1 almost every frame, so gravity's contribution to velocity.z got wiped again
	// before it could accumulate. Folding a per-particle terminal fall speed into the target's .z
	// instead means the needle still gets dragged toward *something*, but that something is
	// falling, not level -- and heavier/bigger needles (bigger p.scale) get a proportionally
	// faster terminal fall speed, same mass proxy used everywhere else.
	float3 wind = float3(windDir * WIND_ACCEL_SCALE * bend, TERMINAL_FALL_SPEED_BASE * p.scale);

	// Surface normal, derived rather than stored -- see the Particle struct comment in
	// PineNeedles.h. Valid as long as basisU/basisV stay orthonormal, which they do because both
	// get rotated by the exact same transform each step (see below).
	float3 n = cross(p.basisU, p.basisV);

	float3 relWind = wind - p.velocity;
	float sp = length(relWind) + 1e-4;
	float nc = dot(n, relWind);

	// p.scale doubles as a mass proxy: divide the wind-driven terms (pressure force, drag
	// response rate) by it and multiply gravity's pull by it, so one dial makes bigger needles
	// both less wind-responsive AND faster-falling, instead of two independent knobs drifting out
	// of sync with each other.
	float pf = PRESSURE_SCALE * nc * abs(nc) / p.scale;

	// Pressure force + gravity integrate normally, but drag is applied as a clamped exponential
	// blend toward the wind velocity instead of a force term (relWind * DRAG_SCALE * sp) that
	// can overshoot. That force-based form is what the reference sim (and the first port of it
	// here) used, and it's unconditionally stable at the reference's small "meters" scale -- but
	// Skyrim's world units are ~70x larger, so `sp` (relative wind speed in these units) is
	// proportionally larger too, and DRAG_SCALE*sp*dt regularly exceeded 1.0: each step's
	// velocity update overshot past matching the wind and landed on the *opposite* side, then
	// overshot back the other way the next step, forever -- an explicit-Euler instability that
	// showed up as velocity (and therefore position) flipping between two states every single
	// frame. A `saturate()`-clamped lerp toward the wind velocity can approach it but never pass
	// it, so this is stable regardless of DRAG_SCALE/dt/sp magnitude.
	float3 nonDragForce = n * pf + float3(0.0, 0.0, GRAVITY * p.scale);
	p.velocity += nonDragForce * dt;
	float dragBlend = saturate((DRAG_SCALE / p.scale) * sp * dt);
	p.velocity = lerp(p.velocity, wind, dragBlend);
	p.velocity *= VELOCITY_DAMPING;

	float speed = length(p.velocity);
	if (speed > MAX_SPEED)
		p.velocity *= MAX_SPEED / speed;

	p.position += p.velocity * dt;
	p.age += dt;

	// Per-particle-per-frame turbulence noise for the angular velocity and axis drift -- salted
	// by index and the current (quantized) frame time so it's fresh every step, decorrelated
	// between particles (principle: per-particle individual variation, not one shared wobble).
	uint tHash = asuint(floor(Time * 60.0));
	uint hOmega = Random::murmur3(uint3(index, tHash, 11), 0x165667B1u);
	uint hAxisX = Random::murmur3(uint3(index, tHash, 12), 0x9E3779B9u);
	uint hAxisY = Random::murmur3(uint3(index, tHash, 13), 0x85EBCA6Bu);
	uint hAxisZ = Random::murmur3(uint3(index, tHash, 14), 0xC2B2AE35u);
	float omegaNoise = hOmega / 4294967295.0 * 2.0 - 1.0;
	float3 axisNoise = float3(hAxisX, hAxisY, hAxisZ) / 4294967295.0 * 2.0 - 1.0;

	p.omega = (p.omega + (nc * OMEGA_WIND_COUPLE + omegaNoise * OMEGA_TURBULENCE) * dt) * OMEGA_DAMPING;
	p.omega = clamp(p.omega, -OMEGA_MAX, OMEGA_MAX);

	p.rotAxis = normalize(p.rotAxis + axisNoise * AXIS_DRIFT_RATE * dt);

	float ang = p.omega * dt;
	p.basisU = RotateAroundAxis(p.basisU, p.rotAxis, ang);
	p.basisV = RotateAroundAxis(p.basisV, p.rotAxis, ang);

	Particles[index] = p;
}
