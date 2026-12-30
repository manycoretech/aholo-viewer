#include "abi.hlsli"
#include "lod_math.hlsli"

struct Push {
    uint count;
    uint num_leaves;
    uint k_eff;
    uint slice_offset;
    uint slice_count;
    uint groups_x;
};
PUSH_CONSTANTS(Push, push);

READ_BUFFER(0, float4, sorted_pos_idx);
READ_BUFFER(1, uint, lbvh_nodes);
RW_BUFFER(2, uint, knn_idx);
RW_BUFFER(3, uint, knn_deg);

groupshared uint bvh_stack[64][64];

float aabb_dist2(float3 p, float3 bmin, float3 bmax) {
    float3 d = p - clamp(p, bmin, bmax);
    return dot(d, d);
}

void try_insert_neighbor(
    float d2,
    uint orig_id,
    uint u,
    uint k_cap,
    inout float best_d2[16],
    inout uint best_id[16],
    inout uint found,
    inout uint max_slot,
    inout float kth_dist2,
    inout uint kth_id
) {
    if (orig_id == u || !is_finite_f32(d2)) {
        return;
    }
    if (found >= k_cap && (d2 > kth_dist2 || (d2 == kth_dist2 && orig_id >= kth_id))) {
        return;
    }
    uint target = (found < k_cap) ? found : max_slot;
    if (found < k_cap) {
        found += 1u;
    }
    uint new_max_slot = 0u;
    float new_kth_d2 = -1.0f;
    uint new_kth_id = 0u;
    [unroll] for (uint s = 0u; s < 16u; ++s) {
        if (s == target) {
            best_d2[s] = d2;
            best_id[s] = orig_id;
        }
        if (s < found) {
            if (best_d2[s] > new_kth_d2 || (best_d2[s] == new_kth_d2 && best_id[s] > new_kth_id)) {
                new_kth_d2 = best_d2[s];
                new_kth_id = best_id[s];
                new_max_slot = s;
            }
        }
    }
    if (found >= k_cap) {
        max_slot = new_max_slot;
        kth_dist2 = new_kth_d2;
        kth_id = new_kth_id;
    }
}

[numthreads(64, 1, 1)] void main(uint3 group_id : SV_GroupID, uint local_id : SV_GroupIndex) {
    uint gid = group_id.x + group_id.y * push.groups_x;
    uint tid = gid * 64u + local_id;
    if (tid >= push.slice_count) {
        return;
    }
    uint r = push.slice_offset + tid;
    if (r >= push.count) {
        return;
    }

    float4 q_raw = sorted_pos_idx[r];
    float3 q_pos = q_raw.xyz;
    uint u = asuint(q_raw.w);
    uint k_cap = min(push.k_eff, 16u);
    if (k_cap == 0u || push.count <= 1u || push.num_leaves == 0u || !is_finite_f3(q_pos)) {
        knn_deg[u] = 0u;
        return;
    }

    float best_d2[16];
    uint best_id[16];
    [unroll] for (uint init_s = 0u; init_s < 16u; ++init_s) {
        best_d2[init_s] = LOD_FLT_MAX;
        best_id[init_s] = 0xFFFFFFFFu;
    }
    uint found = 0u;
    uint max_slot = 0u;
    float kth_dist2 = LOD_FLT_MAX;
    uint kth_id = 0xFFFFFFFFu;

    uint seed_lo = (r > 8u) ? (r - 8u) : 0u;
    uint seed_hi = min(push.count - 1u, r + 8u);
    for (uint nr = seed_lo; nr <= seed_hi; ++nr) {
        if (nr == r) {
            continue;
        }
        float4 nb = sorted_pos_idx[nr];
        float3 diff = nb.xyz - q_pos;
        try_insert_neighbor(
            dot(diff, diff), asuint(nb.w), u, k_cap, best_d2, best_id, found, max_slot, kth_dist2, kth_id
        );
    }

    float3 root_min = asfloat(uint3(lbvh_nodes[0u], lbvh_nodes[1u], lbvh_nodes[2u]));
    float3 root_max = asfloat(uint3(lbvh_nodes[4u], lbvh_nodes[5u], lbvh_nodes[6u]));
    float3 root_span = root_max - root_min;
    float root_diag2 = is_finite_f3(root_span) ? dot(root_span, root_span) : 0.0f;

    bvh_stack[0][local_id] = 0u;
    uint sp = 1u;
    uint iter = 0u;

    while (sp > 0u && iter < 2048u) {
        iter += 1u;
        sp -= 1u;
        uint node = bvh_stack[sp][local_id];
        uint base = node * 12u;
        float3 n_min = asfloat(uint3(lbvh_nodes[base + 0u], lbvh_nodes[base + 1u], lbvh_nodes[base + 2u]));
        uint left = lbvh_nodes[base + 3u];
        float3 n_max = asfloat(uint3(lbvh_nodes[base + 4u], lbvh_nodes[base + 5u], lbvh_nodes[base + 6u]));
        uint right = lbvh_nodes[base + 7u];

        float n_dist2 = aabb_dist2(q_pos, n_min, n_max);
        if (n_dist2 >= kth_dist2) {
            continue;
        }

        uint first_pt = lbvh_nodes[base + 8u];
        uint pt_count = lbvh_nodes[base + 9u];

        if (left == 0xFFFFFFFFu) {
            for (uint k = 0u; k < pt_count; ++k) {
                uint leaf_r = first_pt + k;
                if (leaf_r >= seed_lo && leaf_r <= seed_hi) {
                    continue;
                }
                float4 nb = sorted_pos_idx[leaf_r];
                float3 diff = nb.xyz - q_pos;
                try_insert_neighbor(
                    dot(diff, diff), asuint(nb.w), u, k_cap, best_d2, best_id, found, max_slot, kth_dist2, kth_id
                );
            }
            continue;
        }

        float3 diag = n_max - n_min;
        float node_diag2 = dot(diag, diag);
        bool in_clump = (r >= first_pt && r < first_pt + pt_count);
        bool sub_morton_clump = in_clump && (node_diag2 <= 1e-11f * root_diag2);
        if (pt_count > 16u && (node_diag2 <= 1e-8f * n_dist2 || sub_morton_clump)) {
            if (in_clump) {
                uint rel = r - first_pt;
                for (uint s = 1u; s <= 16u; ++s) {
                    uint off = rel + s;
                    uint clump_r = first_pt + ((off < pt_count) ? off : (off - pt_count));
                    if (clump_r >= seed_lo && clump_r <= seed_hi) {
                        continue;
                    }
                    float4 nb = sorted_pos_idx[clump_r];
                    float3 diff = nb.xyz - q_pos;
                    try_insert_neighbor(
                        dot(diff, diff), asuint(nb.w), u, k_cap, best_d2, best_id, found, max_slot, kth_dist2, kth_id
                    );
                }
            } else {
                for (uint s = 0u; s < 16u; ++s) {
                    uint clump_r = first_pt + (s * pt_count) / 16u;
                    if (clump_r >= seed_lo && clump_r <= seed_hi) {
                        continue;
                    }
                    float4 nb = sorted_pos_idx[clump_r];
                    float3 diff = nb.xyz - q_pos;
                    try_insert_neighbor(
                        dot(diff, diff), asuint(nb.w), u, k_cap, best_d2, best_id, found, max_slot, kth_dist2, kth_id
                    );
                }
            }
            continue;
        }

        uint lb = left * 12u;
        uint rb = right * 12u;
        float3 l_min = asfloat(uint3(lbvh_nodes[lb + 0u], lbvh_nodes[lb + 1u], lbvh_nodes[lb + 2u]));
        float3 l_max = asfloat(uint3(lbvh_nodes[lb + 4u], lbvh_nodes[lb + 5u], lbvh_nodes[lb + 6u]));
        float3 r_min = asfloat(uint3(lbvh_nodes[rb + 0u], lbvh_nodes[rb + 1u], lbvh_nodes[rb + 2u]));
        float3 r_max = asfloat(uint3(lbvh_nodes[rb + 4u], lbvh_nodes[rb + 5u], lbvh_nodes[rb + 6u]));

        float dl = aabb_dist2(q_pos, l_min, l_max);
        float dr = aabb_dist2(q_pos, r_min, r_max);

        uint near_node = (dl <= dr) ? left : right;
        float near_d2 = (dl <= dr) ? dl : dr;
        uint far_node = (dl <= dr) ? right : left;
        float far_d2 = (dl <= dr) ? dr : dl;

        if (far_d2 < kth_dist2 && sp < 64u) {
            bvh_stack[sp][local_id] = far_node;
            sp += 1u;
        }
        if (near_d2 < kth_dist2 && sp < 64u) {
            bvh_stack[sp][local_id] = near_node;
            sp += 1u;
        }
    }

    knn_deg[u] = found;
    [unroll] for (uint out_s = 0u; out_s < 16u; ++out_s) {
        if (out_s < found) {
            knn_idx[out_s * push.count + u] = best_id[out_s];
        }
    }
}
