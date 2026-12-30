#include "abi.hlsli"
#include "lod_math.hlsli"

struct Push {
    uint count;
    uint num_leaves;
    uint mode;
    uint groups_x;
};
PUSH_CONSTANTS(Push, push);

READ_BUFFER(0, uint, sorted_morton_keys);
READ_BUFFER(1, float4, sorted_pos_idx);
COHERENT_RW_BUFFER(2, uint, lbvh_nodes);

int karras_delta(int i, int j, int L, uint ki) {
    if (j < 0 || j >= L) {
        return -1;
    }
    uint kj = sorted_morton_keys[uint(j) << 4u];
    uint x = ki ^ kj;
    if (x != 0u) {
        return 31 - int(firstbithigh(x));
    }
    uint ij = uint(i) ^ uint(j);
    return (ij != 0u) ? (63 - int(firstbithigh(ij))) : 64;
}

[numthreads(128, 1, 1)] void main(uint3 group_id : SV_GroupID, uint local_id : SV_GroupIndex) {
    uint gid = group_id.x + group_id.y * push.groups_x;
    uint tid = gid * 128u + local_id;
    uint L = push.num_leaves;
    if (L == 0u || push.count == 0u) {
        return;
    }

    uint leaf_base = (L > 1u) ? (L - 1u) : 0u;

    if (push.mode == 0u) {
        if (tid < L) {
            uint first_pt = tid << 4u;
            uint pt_count = min(16u, push.count - first_pt);
            float3 bmin = float3(LOD_FLT_MAX, LOD_FLT_MAX, LOD_FLT_MAX);
            float3 bmax = float3(-LOD_FLT_MAX, -LOD_FLT_MAX, -LOD_FLT_MAX);
            bool any_finite = false;
            for (uint k = 0u; k < pt_count; ++k) {
                float3 p = sorted_pos_idx[first_pt + k].xyz;
                if (is_finite_f3(p)) {
                    bmin = min(bmin, p);
                    bmax = max(bmax, p);
                    any_finite = true;
                }
            }
            if (!any_finite) {
                bmin = float3(0.0f, 0.0f, 0.0f);
                bmax = float3(0.0f, 0.0f, 0.0f);
            }
            uint leaf_node = leaf_base + tid;
            uint nb = leaf_node * 12u;
            lbvh_nodes[nb + 0u] = asuint(bmin.x);
            lbvh_nodes[nb + 1u] = asuint(bmin.y);
            lbvh_nodes[nb + 2u] = asuint(bmin.z);
            lbvh_nodes[nb + 3u] = 0xFFFFFFFFu;
            lbvh_nodes[nb + 4u] = asuint(bmax.x);
            lbvh_nodes[nb + 5u] = asuint(bmax.y);
            lbvh_nodes[nb + 6u] = asuint(bmax.z);
            lbvh_nodes[nb + 7u] = 0xFFFFFFFFu;
            lbvh_nodes[nb + 8u] = first_pt;
            lbvh_nodes[nb + 9u] = pt_count;
            if (L == 1u) {
                lbvh_nodes[nb + 10u] = 0xFFFFFFFFu;
            }
            lbvh_nodes[nb + 11u] = 0u;
        }

        if (L > 1u && tid < L - 1u) {
            int i = int(tid);
            int iL = int(L);
            uint ki = sorted_morton_keys[tid << 4u];
            int d_prev = karras_delta(i, i - 1, iL, ki);
            int d_next = karras_delta(i, i + 1, iL, ki);
            int d = (d_next > d_prev) ? 1 : -1;
            int delta_min = (d > 0) ? d_prev : d_next;

            int l_max = 2;
            while (karras_delta(i, i + l_max * d, iL, ki) > delta_min) {
                l_max <<= 1;
            }
            int l_len = 0;
            for (int t = l_max >> 1; t >= 1; t >>= 1) {
                if (karras_delta(i, i + (l_len + t) * d, iL, ki) > delta_min) {
                    l_len += t;
                }
            }
            int j = i + l_len * d;
            int first_leaf = min(i, j);
            int last_leaf = max(i, j);
            int range_len = last_leaf - first_leaf;

            uint k_first = sorted_morton_keys[uint(first_leaf) << 4u];
            int delta_node = karras_delta(first_leaf, last_leaf, iL, k_first);
            int step = 1;
            while (step < range_len) {
                step <<= 1;
            }
            int split = first_leaf;
            for (int s = step >> 1; s >= 1; s >>= 1) {
                int cand = split + s;
                if (cand < last_leaf && karras_delta(first_leaf, cand, iL, k_first) > delta_node) {
                    split = cand;
                }
            }

            uint left_child = (split == first_leaf) ? (leaf_base + uint(split)) : uint(split);
            uint right_child = (split + 1 == last_leaf) ? (leaf_base + uint(split + 1)) : uint(split + 1);
            uint first_pt = uint(first_leaf) << 4u;
            uint end_pt = min(push.count, (uint(last_leaf) + 1u) << 4u);

            uint ib = tid * 12u;
            lbvh_nodes[ib + 0u] = 0u;
            lbvh_nodes[ib + 1u] = 0u;
            lbvh_nodes[ib + 2u] = 0u;
            lbvh_nodes[ib + 3u] = left_child;
            lbvh_nodes[ib + 4u] = 0u;
            lbvh_nodes[ib + 5u] = 0u;
            lbvh_nodes[ib + 6u] = 0u;
            lbvh_nodes[ib + 7u] = right_child;
            lbvh_nodes[ib + 8u] = first_pt;
            lbvh_nodes[ib + 9u] = end_pt - first_pt;
            if (tid == 0u) {
                lbvh_nodes[ib + 10u] = 0xFFFFFFFFu;
            }
            lbvh_nodes[ib + 11u] = 0u;

            lbvh_nodes[left_child * 12u + 10u] = tid;
            lbvh_nodes[right_child * 12u + 10u] = tid;
        }
        return;
    }

    if (L <= 1u || tid >= L) {
        return;
    }

    uint leaf_node = leaf_base + tid;
    uint curr = lbvh_nodes[leaf_node * 12u + 10u];
    while (curr != 0xFFFFFFFFu) {
        DeviceMemoryBarrier();
        uint old_visited = 0u;
        InterlockedAdd(lbvh_nodes[curr * 12u + 11u], 1u, old_visited);
        if (old_visited == 0u) {
            break;
        }
        DeviceMemoryBarrier();
        uint cb = curr * 12u;
        uint lb = lbvh_nodes[cb + 3u] * 12u;
        uint rb = lbvh_nodes[cb + 7u] * 12u;
        float3 lmin = asfloat(uint3(lbvh_nodes[lb + 0u], lbvh_nodes[lb + 1u], lbvh_nodes[lb + 2u]));
        float3 lmax = asfloat(uint3(lbvh_nodes[lb + 4u], lbvh_nodes[lb + 5u], lbvh_nodes[lb + 6u]));
        float3 rmin = asfloat(uint3(lbvh_nodes[rb + 0u], lbvh_nodes[rb + 1u], lbvh_nodes[rb + 2u]));
        float3 rmax = asfloat(uint3(lbvh_nodes[rb + 4u], lbvh_nodes[rb + 5u], lbvh_nodes[rb + 6u]));
        float3 cmin = min(lmin, rmin);
        float3 cmax = max(lmax, rmax);
        lbvh_nodes[cb + 0u] = asuint(cmin.x);
        lbvh_nodes[cb + 1u] = asuint(cmin.y);
        lbvh_nodes[cb + 2u] = asuint(cmin.z);
        lbvh_nodes[cb + 4u] = asuint(cmax.x);
        lbvh_nodes[cb + 5u] = asuint(cmax.y);
        lbvh_nodes[cb + 6u] = asuint(cmax.z);
        DeviceMemoryBarrier();
        curr = lbvh_nodes[cb + 10u];
    }
}
