#include "abi.hlsli"
#include "lod_math.hlsli"

struct Push {
    uint count;
    uint pair_count;
    uint sh_rest_count;
    uint slice_offset;
    uint slice_count;
    uint mode;
    uint groups_x;
};
PUSH_CONSTANTS(Push, push);

READ_BUFFER(0, float4, geom_in);
READ_BUFFER(1, float, sh_dc_in);
READ_BUFFER(2, float, sh_rest_in);
READ_BUFFER(3, uint, pair_u);
READ_BUFFER(4, uint, pair_v);
READ_BUFFER(5, float4, temp_merged_geom);
READ_BUFFER(6, uint, valid_merged_flags);
READ_BUFFER(7, uint, merged_offsets);
READ_BUFFER(8, uint, unused_flags);
READ_BUFFER(9, uint, unused_offsets);
RW_BUFFER(10, float4, geom_out);
RW_BUFFER(11, float, sh_dc_out);
RW_BUFFER(12, float, sh_rest_out);

[numthreads(128, 1, 1)] void main(uint3 group_id : SV_GroupID, uint local_id : SV_GroupIndex) {
    uint gid = group_id.x + group_id.y * push.groups_x;
    uint tid = gid * 128u + local_id;
    if (tid >= push.slice_count) {
        return;
    }

    if (push.mode == 0u) {
        uint p = push.slice_offset + tid;
        if (p >= push.pair_count || valid_merged_flags[p] == 0u) {
            return;
        }
        uint dst = merged_offsets[p];
        float4 mg0 = temp_merged_geom[p * 3u + 0u];
        float4 mg1 = temp_merged_geom[p * 3u + 1u];
        float4 mg2 = temp_merged_geom[p * 3u + 2u];
        geom_out[dst * 3u + 0u] = mg0;
        geom_out[dst * 3u + 1u] = float4(mg1.xyz, 0.0f);
        geom_out[dst * 3u + 2u] = mg2;

        uint u = pair_u[p];
        uint v = pair_v[p];
        float w0 = 0.5f;
        float w1 = 0.5f;
        float log_total_w = -1e30f;
        bool has_pos_w = false;
        compute_area_weights(
            geom_in[u * 3u + 1u].xyz, geom_in[u * 3u + 0u].w, geom_in[v * 3u + 1u].xyz, geom_in[v * 3u + 0u].w, w0, w1,
            log_total_w, has_pos_w
        );

        sh_dc_out[dst * 3u + 0u] = w0 * sh_dc_in[u * 3u + 0u] + w1 * sh_dc_in[v * 3u + 0u];
        sh_dc_out[dst * 3u + 1u] = w0 * sh_dc_in[u * 3u + 1u] + w1 * sh_dc_in[v * 3u + 1u];
        sh_dc_out[dst * 3u + 2u] = w0 * sh_dc_in[u * 3u + 2u] + w1 * sh_dc_in[v * 3u + 2u];

        uint base_u = u * push.sh_rest_count;
        uint base_v = v * push.sh_rest_count;
        uint base_dst = dst * push.sh_rest_count;
        for (uint k = 0u; k < push.sh_rest_count; ++k) {
            sh_rest_out[base_dst + k] = w0 * sh_rest_in[base_u + k] + w1 * sh_rest_in[base_v + k];
        }
        return;
    }

    uint i = push.slice_offset + tid;
    if (i >= push.count || unused_flags[i] == 0u) {
        return;
    }
    uint base_unused = (push.pair_count > 0u) ? merged_offsets[push.pair_count] : 0u;
    uint dst = base_unused + unused_offsets[i];

    geom_out[dst * 3u + 0u] = geom_in[i * 3u + 0u];
    geom_out[dst * 3u + 1u] = float4(geom_in[i * 3u + 1u].xyz, 0.0f);
    geom_out[dst * 3u + 2u] = geom_in[i * 3u + 2u];

    sh_dc_out[dst * 3u + 0u] = sh_dc_in[i * 3u + 0u];
    sh_dc_out[dst * 3u + 1u] = sh_dc_in[i * 3u + 1u];
    sh_dc_out[dst * 3u + 2u] = sh_dc_in[i * 3u + 2u];

    uint src_rest = i * push.sh_rest_count;
    uint dst_rest = dst * push.sh_rest_count;
    for (uint k = 0u; k < push.sh_rest_count; ++k) {
        sh_rest_out[dst_rest + k] = sh_rest_in[src_rest + k];
    }
}
