// Copyright (c) 2026 Samuel Martin
// SPDX-License-Identifier: MIT

// One group per emitter or point contact. The first lane of an emitter
// updates its persistent fractional carry once. Lanes then take disjoint
// spawn indices, each with a separate random stream. This keeps high-rate
// effects parallel without changing spawn counts or requiring a CPU scan.
// Point contacts have their own quota and never modify the shared carry.
//
// Runs before the sim pass over the SAME buffers; the rendergraph emits the
// emit -> sim barrier from the pass hints (particles + freeList RW).

#define TERRAIN_NOPC
#include "common.hlsli"
#include "particles.hlsli"
#include "terrain_river.hlsli"
#include "terrain_swash.hlsli"
#include "terrain_water_palette.hlsli"
#include "procedural_surface.hlsli"
#include "placement_ground.hlsli"
#include "terrain_tracks.hlsli"

GPU_PUSH(ParticlesEmitPush, pcEmit);

// Pop one slot off the free-list stack; false when the pool is exhausted.
// The transient count underflow is benign: every failing thread restores
// its decrement, and only a return value of old >= 1 hands a slot out.
bool PopFreeSlot(uint maxParticles, out uint slot)
{
    slot = 0u;
    uint old;
    InterlockedAdd(pcEmit.freeList.Get().count, -1u, old);
    if (old < 1u || old > maxParticles)
    {
        InterlockedAdd(pcEmit.freeList.Get().count, 1u);
        return false;
    }
    slot = pcEmit.freeList.Get().slots[old - 1u];
    return slot < maxParticles;
}

// Cone sample: spawn point on the base disc (radius r, axis-orthogonal)
// and a velocity direction inside the spread cone around the axis,
// solid-angle weighted (theta = spread * sqrt(u)).
void SampleCone(float3 center, float3 axis, float radius, float spread,
    float speed, inout uint rng, out float3 pos, out float3 vel)
{
    // Stable axis-orthogonal basis (axis is normalized at upload).
    float3 up = abs(axis.y) < 0.95 ? float3(0, 1, 0) : float3(1, 0, 0);
    float3 tangent = normalize(cross(up, axis));
    float3 bitangent = cross(axis, tangent);

    float ang = ParticleRand01(rng) * 2.0 * 3.14159265;
    float rr = radius * sqrt(ParticleRand01(rng));
    float3 disc = tangent * (cos(ang) * rr) + bitangent * (sin(ang) * rr);
    pos = center + disc;

    float theta = spread * sqrt(ParticleRand01(rng));
    float phi = ParticleRand01(rng) * 2.0 * 3.14159265;
    float st, ct, sp, cp;
    sincos(theta, st, ct);
    sincos(phi, sp, cp);
    float3 dir = axis * ct
        + tangent * (st * cp) + bitangent * (st * sp);
    vel = dir * speed;
}

// Mirrors tour::terrain_lod::ShoreSpray (80 bytes). Every address points
// into the current flight or a resident terrain resource.
struct ShoreSpray {
    uint64_t contours, roots, layers, frameUniforms;
    uint layerCount, blocks, atlas, riverAtlas;
    float2 origin;
    float invWorld, baseY, range, snowLine;
    float2 wind;
};

// Use a small tournament to favour nearby, longer segments. Only the
// winning crossing incurs paint, bed and wave evaluation.
bool SampleShore(ShoreSpray spray, uint segments, float level, float radius,
                 inout uint rng, out float3 source, out float2 drift)
{
    source = 0;
    drift = 0;
    GPU_PTR_READ(FrameUniforms) frame = GPU_PTR_READ(FrameUniforms)(spray.frameUniforms);
    float3 eye = frame.Get().cameraPos.xyz;
    if (abs(eye.y-level) >= SwashEndDistance)
        return false;
    float best = 1.e20f;
    float4 ab = 0;
    [unroll] for (uint j = 0; j < 4; ++j) {
        rng = ParticleHash(rng);
        float4 edge = vk::RawBufferLoad<float4>(spray.contours + 32u + 16u * (rng % segments));
        float2 offset = .5f * (edge.xy + edge.zw) - eye.xz;
        float2 span = edge.zw - edge.xy;
        float score = (4.f + dot(offset,offset)) / max(.001f,dot(span,span));
        if (score < best) {
            best = score;
            ab = edge;
        }
    }
    float2 crossing = lerp(ab.xy,ab.zw,ParticleRand01(rng));
    float2 uv = (crossing - spray.origin) * spray.invWorld;
    if (any(uv < 0.f) || any(uv > 1.f) || distance(eye.xz,crossing) >= SwashEndDistance)
        return false;
    // At an ecotope overlap, follow the strongest local ribbon. The
    // camera's ecotope can be different from the one under the breaker.
    float4 paint = ShorePaint(uv, spray.blocks, GPU_PTR_READ(TerrainPatches)(spray.roots));
    float3 shape = 0;
    float opacity = 0;
    [loop] for (uint i = 0; i < spray.layerCount; ++i) {
        SurfaceLayer layer = vk::RawBufferLoad<SurfaceLayer>(spray.layers + i*64u);
        float weight = SurfaceWeight(layer, paint, float3(crossing.x,level,crossing.y),
                                     spray.snowLine, spray.wind, frame) * layer.shape.w;
        if (weight > opacity) {
            opacity = weight;
            shape = layer.shape.xyz;
        }
    }
    if (opacity <= 0.f || shape.z <= 0.f)
        return false;
    SwashProfile profile = SwashAt(crossing, uv, eye, level, spray.invWorld,
        spray.baseY, spray.range, spray.atlas, shape, pcEmit.time);
    if (profile.lift <= 0.f)
        return false;

    // Solve the crest phase analytically. Two crests can occupy the
    // strip. The envelope gives priority to the one clear of either end.
    const float tau = 6.283185307f;
    const float period = tau / SwashSpanPhase;
    float inner = SwashWaterline + frac(.25f - profile.phase/tau) * period;
    float outer = inner + period;
    float a = SwashEnvelope(inner);
    float b = SwashEnvelope(outer);
    float band = ParticleRand01(rng)*(a+b) < a ? inner : outer;
    // Limit the spawn disc to the shore-facing lip. Offset before the
    // wet test so even the outermost droplet starts over shallow water.
    float spread = min(radius / profile.width, .09f * period);
    band -= spread * ParticleRand01(rng);
    SwashPoint lip = SwashSample(profile, level, band);
    uv = (lip.position.xz - spray.origin) * spray.invWorld;
    if (any(uv < 0.f) || any(uv > 1.f))
        return false;
    float depth = level - (spray.baseY + SwashBed(spray.atlas,uv) * spray.range);
    float shoal = SwashShoal(depth);
    if (shoal <= 0.f)
        return false;
    [branch] if (spray.riverAtlas != 0xffffffffu) {
        // A nonzero tap marks a river or lake, including submerged mouths.
        float4 river = textures[NonUniformResourceIndex(spray.riverAtlas)].GatherRed(samplers[2],uv);
        if (any(river > 0.f))
            return false;
    }
    SwashFoam froth = SwashFroth(lip.position.xz, 0.f, profile.outward, profile.runup,
                                lip.phaseCos, profile.breakage, lip.crest, shoal);
    if (ParticleRand01(rng) >= saturate(2.f * opacity * froth.lip))
        return false;
    source = lip.position;
    float travelSpeed = SwashFrequency * shape.z * profile.width / SwashSpanPhase;
    drift = -profile.outward * travelSpeed * (.32f + .33f*ParticleRand01(rng));
    return true;
}

// Recover the ribbon coordinates from one horizontal sample. Use the same
// diagonal as RiverSurface so the spray follows the water even on bends.
bool RapidTriangle(float2 q, float2 u, float2 v, out float2 st)
{
    float det = u.x*v.y - u.y*v.x;
    st = 0.f;
    if (abs(det) < 1.e-6f)
        return false;
    st = float2(q.x*v.y - q.y*v.x, u.x*q.y - u.y*q.x) / det;
    return all(st >= 0.f) && st.x + st.y <= 1.f;
}

bool RapidAt(RiverSegment segment, float2 xz, out float2 st)
{
    float2 a = segment.a.acrossGradeParam.xy;
    float2 b = segment.b.acrossGradeParam.xy;
    float2 pa = segment.a.centerDistance.xz - xz;
    float2 pb = segment.b.centerDistance.xz - xz;
    st = 0;
    if (any(min(pa-abs(a),pb-abs(b)) > 0) || any(max(pa+abs(a),pb+abs(b)) < 0))
        return false;
    if (RapidTriangle(a-pa, 2.f*a, (pb-b)-(pa-a), st))
        return true;
    if (!RapidTriangle(-b-pb, -2.f*b, (pa+a)-(pb+b), st))
        return false;
    st = 1.f-st;
    return true;
}

// An artist sets a candidate budget in particles/s. Rejection deliberately
// thins the plume at a bend or a flat reach. Never retry a dry sample, and
// leave the pool and carry untouched for other emitters.
bool SampleRapid(float3 eye, float radius, inout uint rng, out float3 source, out float2 drift)
{
    source = 0;
    drift = 0;
    // Bias births towards the observer, with a continuous tail to radius.
    // The sample density is independent of the width of a buried ribbon.
    float angle = 6.2831853f * ParticleRand01(rng);
    float falloff = lerp(.06f,1.f,ParticleRand01(rng));
    float range = radius * falloff * sqrt(ParticleRand01(rng));
    float2 xz = eye.xz + range * float2(cos(angle),sin(angle));
    // A dense river network can contain many segments. Bound the work
    // and rotate the starting index per candidate so all are eligible.
    uint id = ParticleHash(rng) % pcEmit.rapidCount;
    RiverSegment segment;
    float2 st;
    bool found = false;
    [loop] for (uint j = 0; j < min(pcEmit.rapidCount,16u); ++j)
    {
        uint index = vk::RawBufferLoad<uint>(pcEmit.rapids + id*4u);
        segment = vk::RawBufferLoad<RiverSegment>(pcEmit.rivers + index*64u);
        if (RapidAt(segment,xz,st)) {
            found = true;
            break;
        }
        id = id+1u == pcEmit.rapidCount ? 0u : id+1u;
    }
    if (!found)
        return false;
    float4 flow, river;
    float3 p = RiverSurface(segment, st, flow, river);
    float d = distance(p, eye);
    float strength = RiverStrength(flow.z,d) * (1.f-smoothstep(.72f*radius,radius,d));
    if (strength <= 0.f || river.w <= 0.f)
        return false;
    float3 wave = RiverBore(river.xy,0.f,pcEmit.time*river.z);
    float crest = smoothstep(.015f,.33f,wave.x + .25f*abs(wave.z));
    float chance = strength * crest * saturate(river.w);
    float pick = ParticleRand01(rng);
    if (pick >= chance)
        return false;
    // Outside the selected terrain, PlacementGroundY returns the query
    // height. This also rejects hidden channels without an atlas fallback.
    float restY = p.y;
    p.y += RiverStrength(flow.z,d)*wave.x;
    float bedY = PlacementGroundY(pcEmit.ground,p);
    if (bedY >= p.y-.04f)
        return false;
    // A passing crest can wet high gravel briefly. Thin spray there as
    // the sheet loses depth, preserving all births in the main channel.
    float bank = smoothstep(.16f, .40f, bedY - restY);
    if (pick >= chance * (1.f - bank))
        return false;
    source = p + float3(0,.035f,0);
    drift = flow.xy * min(river.z,9.f) * (.37f + .32f*ParticleRand01(rng));
    return true;
}

// Keep the full trajectory on exposed ground. Two short samples at birth
// carry slope into the velocity, avoiding all terrain work during simulation.
bool DriftGround(float2 xz, uint slot, out float y)
{
    y = 0.f;
    float4 paint;
    float h;
    if (!GroundPaintAt(pcEmit.ground, float3(xz.x, 0.f, xz.y), paint, h))
        return false;
    if (paint.a < .5f || paint.g > .14f)
        return false;
    y = PlacementGroundY(pcEmit.ground, float3(xz.x, h, xz.y));
    if (y <= pcEmit.waterLevel + 6.f)
        return false;
    if (slot < 4u) {
        float snow = AlpineWeight(pcEmit.snowLine, y);
        float4 weights = float4(PaletteWeights(paint.rb) * (1.f-snow), snow);
        if (weights[min(slot, 3u)] < .74f)
            return false;
    }
    [branch] if (pcEmit.riverAtlas != 0xffffffffu) {
        float4 map = vk::RawBufferLoad<float4>(pcEmit.ground + 16u);
        float2 uv = (xz - map.xy) * map.w;
        if (any(textures[NonUniformResourceIndex(pcEmit.riverAtlas)].GatherRed(samplers[2], uv) > 0.f))
            return false;
    }
    y += TerrainBumps(xz, pcEmit.bumpHeight).x;
    return true;
}

bool SampleTerrainDrift(ParticleEmitterGpu em, inout uint rng, out float3 source, inout float3 dir)
{
    source = 0.f;
    float sn, cs;
    // DXC can expand sincos into two evaluations. Advance the RNG once
    // so both components use the same angle and stay inside the disc.
    float angle = ParticleRand01(rng) * 6.2831853f;
    sincos(angle, sn, cs);
    float radius = em.position.w * sqrt(ParticleRand01(rng));
    float2 p = em.position.xz + float2(cs, sn) * radius;
    uint slot = uint(em.size.w) & 7u;
    float y;
    if (!DriftGround(p, slot, y))
        return false;
    float speed = length(dir.xz);
    [branch] if (speed > .001f) {
        float reach = clamp(em.velocity.y*em.life.y*speed, .25f, 6.f);
        float endY;
        if (!DriftGround(p + dir.xz*(reach/speed), slot, endY))
            return false;
        float grade = (endY-y)/reach;
        if (abs(grade) > .53f)
            return false;
        dir.y += grade*speed;
        dir = normalize(dir);
    }
    source = float3(p.x, y + em.position.y, p.y);
    return true;
}

#define PARTICLE_EMIT_THREADS 32
groupshared uint spawnQuota;

[numthreads(PARTICLE_EMIT_THREADS, 1, 1)]
void mainCS(uint3 groupId : SV_GroupID, uint lane : SV_GroupIndex)
{
    // Point events share their material's stable row, never its fractional
    // accumulator. Stochastic rounding preserves sub-particle travel quotas.
    uint e = groupId.x;
    bool contact = e >= pcEmit.emitterCount;
    float3 origin = 0, inherited = 0;
    uint quota = 0;
    [branch] if (contact)
    {
        if (!pcEmit.contacts) return;
        uint64_t ptr = pcEmit.contacts + (e - pcEmit.emitterCount) * 32u;
        uint4 source = vk::RawBufferLoad<uint4>(ptr);
        float4 travel = vk::RawBufferLoad<float4>(ptr + 16u);
        uint seed = ParticleHash(pcEmit.frameSeed + groupId.x * 31u);
        quota = uint(travel.w + ParticleRand01(seed));
        origin = asfloat(source.xyz);
        inherited = travel.xyz;
        e = source.w;
    }
    if (e >= pcEmit.emitterCount || e >= (uint)MAX_PARTICLE_EMITTERS)
        return;

    ParticleEmitterGpu em = pcEmit.emitters.Get().emitters[e];
    if (contact)
        em.position.xyz = origin;
    else
    {
        float rate = em.life.z;
        if (rate <= 0.0f) return;
        // All lanes in this group use one emitter row. Only lane zero
        // advances the carry, even on a GPU with multiple waves per group.
        if (lane == 0u) {
            float acc = pcEmit.emitterState.Get().carry[e] + rate * pcEmit.dt;
            pcEmit.emitterState.Get().carry[e] = frac(acc);
            spawnQuota = uint(floor(acc));
        }
        GroupMemoryBarrierWithGroupSync();
        quota = spawnQuota;
    }
    if (lane >= quota)
        return;

    float3 axis = em.direction.xyz;
    float axisLen = length(axis);
    axis = axisLen > 1e-5 ? axis / axisLen : float3(0, 1, 0);

    // The same append counter and segments drive ribbons and airborne
    // droplets. Skip empty coastlines before touching the free list.
    uint segments = 0;
    ShoreSpray shore = (ShoreSpray)0;
    [branch] if (em.life.w == PARTICLE_SHAPE_SHORE) {
        if (pcEmit.shoreline == 0) return;
        shore = GPU_PTR_READ(ShoreSpray)(pcEmit.shoreline).Get();
        segments = vk::RawBufferLoad<uint>(shore.contours + 4u);
        if (!segments) return;
    }
    if (em.life.w == PARTICLE_SHAPE_RAPID && !pcEmit.rapidCount)
        return;
    for (uint k = lane; k < quota; k += PARTICLE_EMIT_THREADS)
    {
        // RNG stream: emitter seed + frame salt + spawn index.
        uint rng = ParticleHash((uint)em.size.w + pcEmit.frameSeed * 7919u
            + k * 104729u + groupId.x * 31u);

        const uint shape = (uint)(em.life.w + 0.5);
        float3 sprayOrigin = 0;
        float2 sprayDrift = 0;
        float3 launch = axis;
        [branch] if (shape == PARTICLE_SHAPE_TERRAIN_DRIFT)
        {
            if (!SampleTerrainDrift(em, rng, sprayOrigin, launch))
                continue;
        }
        else if (shape == PARTICLE_SHAPE_RAPID)
        {
            if (!SampleRapid(em.position.xyz, em.position.w, rng, sprayOrigin, sprayDrift))
                continue;
        }
        else if (shape == PARTICLE_SHAPE_SHORE && shore.layerCount > 0u)
        {
            if (!SampleShore(shore, segments, em.position.y, em.position.w, rng, sprayOrigin, sprayDrift))
                continue;
        }
        uint slot;
        if (!PopFreeSlot(pcEmit.maxParticles, slot))
            break; // reserve only after the wet test
        float life = lerp(em.life.x, em.life.y, ParticleRand01(rng));
        life = max(life, 1e-3); // a zero life would die (and recycle) on spawn

        float speed = lerp(em.velocity.x, em.velocity.y, ParticleRand01(rng));

        float3 pos, vel;
        if (shape == PARTICLE_SHAPE_TERRAIN_DRIFT || shape == PARTICLE_SHAPE_RAPID ||
            (shape == PARTICLE_SHAPE_SHORE && shore.layerCount > 0u))
        {
            SampleCone(sprayOrigin, launch, 0.f, em.direction.w, speed, rng, pos, vel);
            vel.xz += sprayDrift;
        }
        else if (shape == (uint)PARTICLE_SHAPE_SPHERE)
        {
            pos = em.position.xyz + em.position.w * ParticleRandInBall(rng);
            vel = ParticleRandUnit(rng) * speed;
        }
        else if (shape == PARTICLE_SHAPE_SHORE)
        {
            // Standalone WaveSpray has no foam route to follow.
            uint segment = ParticleHash(rng) % segments;
            float4 ab = vk::RawBufferLoad<float4>(shore.contours + 32u + 16u * segment);
            float2 crossing = lerp(ab.xy, ab.zw, ParticleRand01(rng));
            float3 source = float3(crossing.x, em.position.y, crossing.y);
            SampleCone(source, axis, em.position.w, em.direction.w, speed, rng, pos, vel);
        }
        else if (shape == (uint)PARTICLE_SHAPE_BOX)
        {
            SampleCone(em.position.xyz, axis, 0.0, em.direction.w, speed, rng, pos, vel);
            float3 offset;
            offset.x = ParticleRand01(rng);
            offset.y = ParticleRand01(rng);
            offset.z = ParticleRand01(rng);
            pos += (2.0 * offset - 1.0) * em.position.w;
        }
        else if (shape == (uint)PARTICLE_SHAPE_GROUND)
        {
            // Uniform horizontal spawn disc; velocity follows the authored
            // horizontal wind axis with a little randomized divergence.
            float a = ParticleRand01(rng) * 6.2831853;
            float r = em.position.w * sqrt(ParticleRand01(rng));
            pos = em.position.xyz + float3(cos(a) * r, 0.0, sin(a) * r);
            float2 wind = axis.xz;
            wind = dot(wind, wind) > 1e-6 ? normalize(wind) : float2(1.0, 0.0);
            float angle = (ParticleRand01(rng) * 2.0 - 1.0) * em.direction.w;
            float sn, cs;
            sincos(angle, sn, cs);
            vel = float3(wind.x * cs - wind.y * sn, 0.0,
                         wind.x * sn + wind.y * cs) * speed;
        }
        else if (shape == (uint)PARTICLE_SHAPE_POINT)
        {
            SampleCone(em.position.xyz, axis, 0.0, em.direction.w,
                speed, rng, pos, vel);
        }
        else // PARTICLE_SHAPE_CONE (default)
        {
            SampleCone(em.position.xyz, axis, em.position.w, em.direction.w,
                speed, rng, pos, vel);
        }

        // Per-channel tint jitter around the emitter base color.
        float jitter = em.fade.z;
        float3 tint = em.color.rgb;
        if (jitter > 0.0)
        {
            tint *= float3(
                1.0 + (ParticleRand01(rng) * 2.0 - 1.0) * jitter,
                1.0 + (ParticleRand01(rng) * 2.0 - 1.0) * jitter,
                1.0 + (ParticleRand01(rng) * 2.0 - 1.0) * jitter);
            tint = max(tint, float3(0.0, 0.0, 0.0));
        }

        ParticleGpu p;
        p.posLife = float4(pos, life);
        p.velSize = float4(vel + inherited, em.tail.x); // preview generation, zero for gameplay
        p.colorRot = float4(tint, ParticleRand01(rng) * 6.2831853);
        p.params = float4(1.0 / life, (float)e,
            (em.tail.y == PARTICLE_LEAF ? 12.f : em.tail.y == PARTICLE_STRANDS ? 0.f : em.size.z)
                * (ParticleRand01(rng) < 0.5 ? -1.0 : 1.0),
            float(rng));
        p.previousPosLife = p.posLife;
        p.previousColorRot = p.colorRot;
        pcEmit.particles.Get().particles[slot] = p;
    }
}
