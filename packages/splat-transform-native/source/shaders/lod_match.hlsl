#include "abi.hlsli"

struct Push {
    uint count;
    uint max_pairs;
    uint total_pairs;
    uint mode;
    uint groups_x;
};
PUSH_CONSTANTS(Push, push);

READ_BUFFER(0, uint, knn_idx);
READ_BUFFER(1, uint, knn_deg);
READ_BUFFER(2, uint, knn_cost_key);
RW_BUFFER(3, uint, best_cost_key);
RW_BUFFER(4, uint, best_partner);
RW_BUFFER(5, uint, used_flags);
RW_BUFFER(6, uint, flags_out);
READ_BUFFER(7, uint, offsets_or_sorted_u);
RW_BUFFER(8, uint, pair_keys);
RW_BUFFER(9, uint, pair_u);
RW_BUFFER(10, uint, pair_v);

uint sym_edge_hash8(uint u, uint v, uint round_seed) {
    uint lo = min(u, v);
    uint hi = max(u, v);
    uint h = (lo * 0x9E3779B9u) ^ (hi * 0x85EBCA6Bu) ^ (round_seed * 0xC2B2AE35u + 0x27D4EB2Fu);
    h ^= h >> 16u;
    h *= 0x7FEB352Du;
    h ^= h >> 15u;
    return (h >> 24u) % 255u;
}

uint pack_partner_tag(uint self_id, uint partner_id, uint round_seed, bool pack_hash) {
    if (!pack_hash) {
        return partner_id;
    }
    return (sym_edge_hash8(self_id, partner_id, round_seed) << 24u) | partner_id;
}

uint unpack_partner_id(uint raw_tag, bool pack_hash) {
    if (raw_tag == 0xFFFFFFFFu) {
        return 0xFFFFFFFFu;
    }
    return pack_hash ? (raw_tag & 0x00FFFFFFu) : raw_tag;
}

[numthreads(128, 1, 1)] void main(uint3 group_id : SV_GroupID, uint local_id : SV_GroupIndex) {
    uint gid = group_id.x + group_id.y * push.groups_x;
    uint idx = gid * 128u + local_id;
    bool pack_hash = (push.count <= 0x00FFFFFFu);

    if (push.mode == 0u) {
        if (idx < push.count) {
            used_flags[idx] = 0u;
            flags_out[idx] = 0u;
            best_cost_key[idx] = 0xFFFFFFFFu;
            best_partner[idx] = 0xFFFFFFFFu;
        }
        return;
    }

    if (push.mode == 1u) {
        if (idx < push.count && used_flags[idx] == 0u) {
            best_cost_key[idx] = 0xFFFFFFFFu;
            best_partner[idx] = 0xFFFFFFFFu;
        }
        return;
    }

    if (push.mode == 2u) {
        if (idx < push.count && used_flags[idx] == 0u) {
            uint deg = knn_deg[idx];
            uint local_min = 0xFFFFFFFFu;
            for (uint slot = 0u; slot < deg; ++slot) {
                uint edge_idx = slot * push.count + idx;
                uint v = knn_idx[edge_idx];
                if (v < push.count && used_flags[v] == 0u) {
                    uint ck = knn_cost_key[edge_idx];
                    if (ck < 0xFFFFFFFFu) {
                        local_min = min(local_min, ck);
                        InterlockedMin(best_cost_key[v], ck);
                    }
                }
            }
            if (local_min < 0xFFFFFFFFu) {
                InterlockedMin(best_cost_key[idx], local_min);
            }
        }
        return;
    }

    if (push.mode == 3u) {
        if (idx < push.count && used_flags[idx] == 0u) {
            uint deg = knn_deg[idx];
            uint best_ck_u = best_cost_key[idx];
            uint round_seed = push.total_pairs;
            uint local_partner = 0xFFFFFFFFu;
            for (uint slot = 0u; slot < deg; ++slot) {
                uint edge_idx = slot * push.count + idx;
                uint v = knn_idx[edge_idx];
                if (v < push.count && used_flags[v] == 0u) {
                    uint ck = knn_cost_key[edge_idx];
                    if (ck < 0xFFFFFFFFu) {
                        if (ck == best_ck_u) {
                            local_partner = min(local_partner, pack_partner_tag(idx, v, round_seed, pack_hash));
                        }
                        if (ck == best_cost_key[v]) {
                            InterlockedMin(best_partner[v], pack_partner_tag(v, idx, round_seed, pack_hash));
                        }
                    }
                }
            }
            if (local_partner < 0xFFFFFFFFu) {
                InterlockedMin(best_partner[idx], local_partner);
            }
        }
        return;
    }

    if (push.mode == 4u) {
        if (idx < push.count && used_flags[idx] == 0u) {
            uint v = unpack_partner_id(best_partner[idx], pack_hash);
            if (v < push.count && idx < v && used_flags[v] == 0u &&
                unpack_partner_id(best_partner[v], pack_hash) == idx) {
                used_flags[idx] = 1u;
                used_flags[v] = 1u;
                flags_out[idx] = 1u;
            }
        }
        return;
    }

    if (push.mode == 5u) {
        if (idx < push.count && flags_out[idx] != 0u) {
            uint p = offsets_or_sorted_u[idx];
            pair_keys[p] = best_cost_key[idx];
            pair_u[p] = idx;
            pair_v[p] = unpack_partner_id(best_partner[idx], pack_hash);
        }
        return;
    }

    if (push.mode == 6u) {
        if (idx < push.total_pairs) {
            uint u = offsets_or_sorted_u[idx];
            uint v = unpack_partner_id(best_partner[u], pack_hash);
            if (idx < push.max_pairs) {
                pair_u[idx] = u;
                pair_v[idx] = v;
            } else {
                used_flags[u] = 0u;
                used_flags[v] = 0u;
            }
        }
        return;
    }

    if (idx < push.count) {
        flags_out[idx] = (used_flags[idx] == 0u) ? 1u : 0u;
    }
}
