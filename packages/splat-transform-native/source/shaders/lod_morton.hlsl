#include "abi.hlsli"
#include "lod_math.hlsli"

struct Push {
    uint count;
    uint mode;
    uint groups_x;
    uint pad;
};
PUSH_CONSTANTS(Push, push);

READ_BUFFER(0, float4, geom);
RW_BUFFER(1, uint, aabb_u32);
RW_BUFFER(2, uint, morton_keys);
RW_BUFFER(3, uint, morton_vals);
RW_BUFFER(4, float4, sorted_pos_idx);

groupshared uint s_wmin[3][64];
groupshared uint s_wmax[3][64];

[numthreads(256, 1, 1)] void main(uint3 group_id : SV_GroupID, uint local_id : SV_GroupIndex) {
    uint gid = group_id.x + group_id.y * push.groups_x;
    uint idx = gid * 256u + local_id;

    if (push.mode == 0u) {
        if (gid == 0u && local_id < 3u) {
            aabb_u32[local_id] = 0xFFFFFFFFu;
            aabb_u32[local_id + 3u] = 0u;
        }
        return;
    }

    if (push.mode == 1u) {
        uint3 lmin = uint3(0xFFFFFFFFu, 0xFFFFFFFFu, 0xFFFFFFFFu);
        uint3 lmax = uint3(0u, 0u, 0u);
        if (idx < push.count) {
            float3 p = geom[idx * 3u].xyz;
            if (is_finite_f3(p)) {
                uint3 su = uint3(float_to_sortable_u32(p.x), float_to_sortable_u32(p.y), float_to_sortable_u32(p.z));
                lmin = su;
                lmax = su;
            }
        }

        uint wave_size = WaveGetLaneCount();
        uint lane_id = WaveGetLaneIndex();
        uint wave_id = local_id / wave_size;
        uint num_waves = (256u + wave_size - 1u) / wave_size;

        uint3 wmin = uint3(WaveActiveMin(lmin.x), WaveActiveMin(lmin.y), WaveActiveMin(lmin.z));
        uint3 wmax = uint3(WaveActiveMax(lmax.x), WaveActiveMax(lmax.y), WaveActiveMax(lmax.z));
        if (lane_id == 0u) {
            s_wmin[0][wave_id] = wmin.x;
            s_wmin[1][wave_id] = wmin.y;
            s_wmin[2][wave_id] = wmin.z;
            s_wmax[0][wave_id] = wmax.x;
            s_wmax[1][wave_id] = wmax.y;
            s_wmax[2][wave_id] = wmax.z;
        }
        GroupMemoryBarrierWithGroupSync();

        if (local_id < wave_size) {
            uint3 gmin = uint3(0xFFFFFFFFu, 0xFFFFFFFFu, 0xFFFFFFFFu);
            uint3 gmax = uint3(0u, 0u, 0u);
            for (uint base_w = 0u; base_w < num_waves; base_w += wave_size) {
                uint w = base_w + lane_id;
                uint3 cmin = (w < num_waves) ? uint3(s_wmin[0][w], s_wmin[1][w], s_wmin[2][w])
                                             : uint3(0xFFFFFFFFu, 0xFFFFFFFFu, 0xFFFFFFFFu);
                uint3 cmax = (w < num_waves) ? uint3(s_wmax[0][w], s_wmax[1][w], s_wmax[2][w]) : uint3(0u, 0u, 0u);
                gmin.x = min(gmin.x, WaveActiveMin(cmin.x));
                gmin.y = min(gmin.y, WaveActiveMin(cmin.y));
                gmin.z = min(gmin.z, WaveActiveMin(cmin.z));
                gmax.x = max(gmax.x, WaveActiveMax(cmax.x));
                gmax.y = max(gmax.y, WaveActiveMax(cmax.y));
                gmax.z = max(gmax.z, WaveActiveMax(cmax.z));
            }
            if (local_id < 3u) {
                uint axis_min = (local_id == 0u) ? gmin.x : ((local_id == 1u) ? gmin.y : gmin.z);
                uint axis_max = (local_id == 0u) ? gmax.x : ((local_id == 1u) ? gmax.y : gmax.z);
                if (axis_min <= axis_max) {
                    InterlockedMin(aabb_u32[local_id], axis_min);
                    InterlockedMax(aabb_u32[local_id + 3u], axis_max);
                }
            }
        }
        return;
    }

    if (push.mode == 2u) {
        if (idx >= push.count) {
            return;
        }
        uint3 umin = uint3(aabb_u32[0], aabb_u32[1], aabb_u32[2]);
        uint3 umax = uint3(aabb_u32[3], aabb_u32[4], aabb_u32[5]);
        float3 bmin = float3(0.0f, 0.0f, 0.0f);
        float3 scale = float3(0.0f, 0.0f, 0.0f);
        if (umin.x <= umax.x && umin.y <= umax.y && umin.z <= umax.z) {
            bmin = float3(sortable_u32_to_float(umin.x), sortable_u32_to_float(umin.y), sortable_u32_to_float(umin.z));
            float3 bmax =
                float3(sortable_u32_to_float(umax.x), sortable_u32_to_float(umax.y), sortable_u32_to_float(umax.z));
            float3 span = bmax - bmin;
            float sx = (is_finite_f32(span.x) && span.x > 0.0f) ? (1024.0f / span.x) : 0.0f;
            float sy = (is_finite_f32(span.y) && span.y > 0.0f) ? (1024.0f / span.y) : 0.0f;
            float sz = (is_finite_f32(span.z) && span.z > 0.0f) ? (1024.0f / span.z) : 0.0f;
            scale = float3(
                is_finite_f32(sx) ? sx : 0.0f, is_finite_f32(sy) ? sy : 0.0f, is_finite_f32(sz) ? sz : 0.0f
            );
        }
        float3 p = geom[idx * 3u].xyz;
        morton_keys[idx] = is_finite_f3(p) ? encode_morton_30(p, bmin, scale) : 0u;
        morton_vals[idx] = idx;
        return;
    }

    if (idx < push.count) {
        uint orig = morton_vals[idx];
        float3 p = geom[orig * 3u].xyz;
        sorted_pos_idx[idx] = float4(p, asfloat(orig));
    }
}
