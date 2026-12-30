#include "abi.hlsli"
#include "lod_math.hlsli"

struct Push {
    uint pair_count;
    uint slice_offset;
    uint slice_count;
    uint groups_x;
    float scale_boost;
};
PUSH_CONSTANTS(Push, push);

READ_BUFFER(0, float4, geom_in);
READ_BUFFER(1, uint, pair_u);
READ_BUFFER(2, uint, pair_v);
RW_BUFFER(3, float4, temp_merged_geom);
RW_BUFFER(4, uint, valid_merged_flags);

[numthreads(128, 1, 1)] void main(uint3 group_id : SV_GroupID, uint local_id : SV_GroupIndex) {
    uint gid = group_id.x + group_id.y * push.groups_x;
    uint tid = gid * 128u + local_id;
    if (tid >= push.slice_count) {
        return;
    }
    uint p = push.slice_offset + tid;
    if (p >= push.pair_count) {
        return;
    }

    uint u = pair_u[p];
    uint v = pair_v[p];

    float4 u_g0 = geom_in[u * 3u + 0u];
    float4 u_g1 = geom_in[u * 3u + 1u];
    float4 u_g2 = geom_in[u * 3u + 2u];
    float4 v_g0 = geom_in[v * 3u + 0u];
    float4 v_g1 = geom_in[v * 3u + 1u];
    float4 v_g2 = geom_in[v * 3u + 2u];

    float3 mean_u = u_g0.xyz;
    float3 mean_v = v_g0.xyz;
    float op_u = u_g0.w;
    float op_v = v_g0.w;
    float3 s_u = u_g1.xyz;
    float3 s_v = v_g1.xyz;

    if (!is_finite_f3(mean_u) || !is_finite_f3(mean_v) || !is_finite_f3(s_u) || !is_finite_f3(s_v)) {
        temp_merged_geom[p * 3u + 0u] = float4(0.0f, 0.0f, 0.0f, 0.0f);
        temp_merged_geom[p * 3u + 1u] = float4(0.0f, 0.0f, 0.0f, 0.5f);
        temp_merged_geom[p * 3u + 2u] = float4(0.0f, 0.0f, 0.0f, 1.0f);
        valid_merged_flags[p] = 0u;
        return;
    }

    float w0 = 0.5f;
    float w1 = 0.5f;
    float log_total_w = -1e30f;
    bool has_pos_w = false;
    compute_area_weights(s_u, op_u, s_v, op_v, w0, w1, log_total_w, has_pos_w);

    float3 delta = mean_v - mean_u;
    float3 out_mean = mean_u + w1 * delta;
    if (!is_finite_f3(delta) || !is_finite_f3(out_mean)) {
        temp_merged_geom[p * 3u + 0u] = float4(0.0f, 0.0f, 0.0f, 0.0f);
        temp_merged_geom[p * 3u + 1u] = float4(0.0f, 0.0f, 0.0f, w0);
        temp_merged_geom[p * 3u + 2u] = float4(0.0f, 0.0f, 0.0f, 1.0f);
        valid_merged_flags[p] = 0u;
        return;
    }

    float3 su_abs = abs(s_u);
    float3 sv_abs = abs(s_v);
    float sqrt_w0w1 = sqrt(max(w0 * w1, 0.0f));
    float s_cov = max(max(max3_f32(su_abs), max3_f32(sv_abs)), sqrt_w0w1 * max3_f32(abs(delta)));
    if (!is_finite_f32(s_cov) || s_cov <= 0.0f) {
        temp_merged_geom[p * 3u + 0u] = float4(out_mean, 0.0f);
        temp_merged_geom[p * 3u + 1u] = float4(0.0f, 0.0f, 0.0f, w0);
        temp_merged_geom[p * 3u + 2u] = float4(0.0f, 0.0f, 0.0f, 1.0f);
        valid_merged_flags[p] = 0u;
        return;
    }

    float inv_sc = 1.0f / s_cov;
    float3x3 R_u = quat_to_rot(normalize_quat_safe(u_g2));
    float3x3 R_v = quat_to_rot(normalize_quat_safe(v_g2));
    float sqrt_w0 = sqrt(max(w0, 0.0f));
    float sqrt_w1 = sqrt(max(w1, 0.0f));

    float G[7][3];
    float3 a = sqrt_w0 * (su_abs * inv_sc);
    float3 b = sqrt_w1 * (sv_abs * inv_sc);
    float3 d_sc = delta * (sqrt_w0w1 * inv_sc);

    G[0][0] = a.x * R_u[0][0];
    G[0][1] = a.x * R_u[1][0];
    G[0][2] = a.x * R_u[2][0];
    G[1][0] = a.y * R_u[0][1];
    G[1][1] = a.y * R_u[1][1];
    G[1][2] = a.y * R_u[2][1];
    G[2][0] = a.z * R_u[0][2];
    G[2][1] = a.z * R_u[1][2];
    G[2][2] = a.z * R_u[2][2];

    G[3][0] = b.x * R_v[0][0];
    G[3][1] = b.x * R_v[1][0];
    G[3][2] = b.x * R_v[2][0];
    G[4][0] = b.y * R_v[0][1];
    G[4][1] = b.y * R_v[1][1];
    G[4][2] = b.y * R_v[2][1];
    G[5][0] = b.z * R_v[0][2];
    G[5][1] = b.z * R_v[1][2];
    G[5][2] = b.z * R_v[2][2];

    G[6][0] = d_sc.x;
    G[6][1] = d_sc.y;
    G[6][2] = d_sc.z;

    float4 q_out = float4(0.0f, 0.0f, 0.0f, 1.0f);
    for (uint sweep = 0u; sweep < 5u; ++sweep) {
        jacobi_step_7x3(G, q_out, 0u, 1u, 2u, -1.0f);
        jacobi_step_7x3(G, q_out, 0u, 2u, 1u, 1.0f);
        jacobi_step_7x3(G, q_out, 1u, 2u, 0u, -1.0f);
        q_out = normalize_quat_safe(q_out);
    }
    if (q_out.w < 0.0f) {
        q_out = -q_out;
    }

    float3 col_norm = float3(col_scaled_norm_7(G, 0u, 0u), col_scaled_norm_7(G, 0u, 1u), col_scaled_norm_7(G, 0u, 2u));
    float scale_floor = max(s_cov * 1e-7f, 1e-30f);
    float3 out_scale = max(s_cov * col_norm, float3(scale_floor, scale_floor, scale_floor));
    out_scale *= push.scale_boost;

    float log_out_area = -1e30f;
    bool area_ok = try_log_area(out_scale, log_out_area);
    float out_opacity = 0.0f;
    if (area_ok && has_pos_w) {
        float log_op = log_total_w - log_out_area;
        if (log_op > 0.0f) {
            out_scale *= exp(min(log_op, 240.0f) * (1.0f / 3.0f));
            out_opacity = 1.0f;
        } else {
            out_opacity = (log_op < -80.0f) ? 0.0f : exp(log_op);
        }
    }

    bool valid = is_finite_f3(out_mean) && is_finite_f3(out_scale) && out_scale.x > 0.0f && out_scale.y > 0.0f &&
                 out_scale.z > 0.0f && is_finite_f32(out_opacity) && (out_opacity >= LOD_OPACITY_PRUNE);

    temp_merged_geom[p * 3u + 0u] = float4(out_mean, out_opacity);
    temp_merged_geom[p * 3u + 1u] = float4(out_scale, w0);
    temp_merged_geom[p * 3u + 2u] = q_out;
    valid_merged_flags[p] = valid ? 1u : 0u;
}
