#include "abi.hlsli"
#include "lod_math.hlsli"

struct Push {
    uint count;
    uint sh_rest_count;
    uint slice_offset;
    uint slice_count;
    uint groups_x;
    float sample0_x;
    float sample0_y;
    float sample0_z;
};
PUSH_CONSTANTS(Push, push);

READ_BUFFER(0, float4, geom);
READ_BUFFER(1, float, sh_dc);
READ_BUFFER(2, float, sh_rest);
READ_BUFFER(3, uint, knn_idx);
READ_BUFFER(4, uint, knn_deg);
RW_BUFFER(5, uint, knn_cost_key);

[numthreads(128, 1, 1)] void main(uint3 group_id : SV_GroupID, uint local_id : SV_GroupIndex) {
    uint gid = group_id.x + group_id.y * push.groups_x;
    uint tid = gid * 128u + local_id;
    if (tid >= push.slice_count) {
        return;
    }
    uint u = push.slice_offset + tid;
    if (u >= push.count) {
        return;
    }
    uint deg = knn_deg[u];
    if (deg == 0u) {
        return;
    }

    float3 sample0 = float3(push.sample0_x, push.sample0_y, push.sample0_z);
    float s0_norm2 = dot(sample0, sample0);

    float4 u_g0 = geom[u * 3u + 0u];
    float4 u_g1 = geom[u * 3u + 1u];
    float4 u_g2 = geom[u * 3u + 2u];
    float3 u_mean = u_g0.xyz;
    float3 u_s_abs;
    float3 u_sv = safe_hypot_std(u_g1.xyz, u_s_abs);
    float u_log_mass = compute_log_mass(u_s_abs, u_g0.w);
    float4 u_q = normalize_quat_safe(u_g2);
    float3x3 u_R = quat_to_rot(u_q);
    float3 u_loc = mul(u_R, u_sv * sample0);
    float3 u_dc = float3(sh_dc[u * 3u + 0u], sh_dc[u * 3u + 1u], sh_dc[u * 3u + 2u]);

    for (uint slot = 0u; slot < deg; ++slot) {
        uint edge_idx = slot * push.count + u;
        uint v = knn_idx[edge_idx];
        if (v >= push.count || v == u) {
            knn_cost_key[edge_idx] = 0xFFFFFFFFu;
            continue;
        }

        float4 v_g0 = geom[v * 3u + 0u];
        float4 v_g1 = geom[v * 3u + 1u];
        float4 v_g2 = geom[v * 3u + 2u];
        float3 v_mean = v_g0.xyz;
        float3 v_s_abs;
        float3 v_sv = safe_hypot_std(v_g1.xyz, v_s_abs);
        float v_log_mass = compute_log_mass(v_s_abs, v_g0.w);
        float4 v_q = normalize_quat_safe(v_g2);
        float3x3 v_R = quat_to_rot(v_q);
        float3 v_loc = mul(v_R, v_sv * sample0);
        float3 v_dc = float3(sh_dc[v * 3u + 0u], sh_dc[v * 3u + 1u], sh_dc[v * 3u + 2u]);

        bool u_first = (u < v);
        float geo = u_first
                        ? eval_nanogs_geo_cost(
                              u_mean, u_sv, u_log_mass, u_q, u_R, u_loc, v_mean, v_sv, v_log_mass, v_q, v_R, v_loc,
                              s0_norm2
                          )
                        : eval_nanogs_geo_cost(
                              v_mean, v_sv, v_log_mass, v_q, v_R, v_loc, u_mean, u_sv, u_log_mass, u_q, u_R, u_loc,
                              s0_norm2
                          );

        float3 dc_lo = u_first ? u_dc : v_dc;
        float3 dc_hi = u_first ? v_dc : u_dc;
        float3 dc_diff = dc_lo - dc_hi;
        float c_sh = dot(dc_diff, dc_diff);

        if (push.sh_rest_count > 0u) {
            uint lo = u_first ? u : v;
            uint hi = u_first ? v : u;
            uint base_lo = lo * push.sh_rest_count;
            uint base_hi = hi * push.sh_rest_count;
            float4 acc4 = float4(0.0f, 0.0f, 0.0f, 0.0f);
            uint k = 0u;
            for (; k + 4u <= push.sh_rest_count; k += 4u) {
                float4 a = float4(
                    sh_rest[base_lo + k + 0u], sh_rest[base_lo + k + 1u], sh_rest[base_lo + k + 2u],
                    sh_rest[base_lo + k + 3u]
                );
                float4 b = float4(
                    sh_rest[base_hi + k + 0u], sh_rest[base_hi + k + 1u], sh_rest[base_hi + k + 2u],
                    sh_rest[base_hi + k + 3u]
                );
                float4 d4 = a - b;
                acc4 = mad(d4, d4, acc4);
            }
            float rest_sum = (acc4.x + acc4.y) + (acc4.z + acc4.w);
            for (; k < push.sh_rest_count; ++k) {
                float ds = sh_rest[base_lo + k] - sh_rest[base_hi + k];
                rest_sum = mad(ds, ds, rest_sum);
            }
            c_sh += rest_sum;
        }

        knn_cost_key[edge_idx] = cost_to_sortable_key(geo + c_sh);
    }
}
