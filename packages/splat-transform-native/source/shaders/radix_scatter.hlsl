#include "abi.hlsli"

struct Push {
    uint count;
    uint num_tiles;
    uint shift;
    uint groups_x;
};
PUSH_CONSTANTS(Push, push);

READ_BUFFER(0, uint, keys_in);
READ_BUFFER(1, uint, vals_in);
READ_BUFFER(2, uint, tile_offsets);
RW_BUFFER(3, uint, keys_out);
RW_BUFFER(4, uint, vals_out);

groupshared uint s_keys[1024];
groupshared uint s_vals[1024];
groupshared uint4 s_wave_bucket_scan[64];
groupshared uint4 s_bucket_bases;
groupshared uint s_digit_start[256];
groupshared uint s_global_off[256];

uint select_bucket(uint4 v, uint b) {
    return (b == 0u) ? v.x : ((b == 1u) ? v.y : ((b == 2u) ? v.z : v.w));
}

[numthreads(256, 1, 1)] void main(uint3 group_id : SV_GroupID, uint local_id : SV_GroupIndex) {
    uint tile = group_id.x + group_id.y * push.groups_x;
    if (tile >= push.num_tiles) {
        return;
    }

    uint tile_base = tile << 10u;
    uint tile_valid_count = min(1024u, push.count - tile_base);

    [unroll] for (uint k = 0u; k < 4u; ++k) {
        uint local_idx = local_id + (k << 8u);
        if (local_idx < tile_valid_count) {
            s_keys[local_idx] = keys_in[tile_base + local_idx];
            s_vals[local_idx] = vals_in[tile_base + local_idx];
        } else {
            s_keys[local_idx] = 0xFFFFFFFFu;
            s_vals[local_idx] = 0u;
        }
    }
    s_global_off[local_id] = tile_offsets[local_id * push.num_tiles + tile];
    GroupMemoryBarrierWithGroupSync();

    uint lane_base = local_id << 2u;
    uint wave_size = WaveGetLaneCount();
    uint lane_id = WaveGetLaneIndex();
    uint wave_id = local_id / wave_size;
    uint num_waves = (256u + wave_size - 1u) / wave_size;

    [unroll] for (uint sub = 0u; sub < 4u; ++sub) {
        uint sub_shift = push.shift + (sub << 1u);
        uint k0 = s_keys[lane_base + 0u];
        uint k1 = s_keys[lane_base + 1u];
        uint k2 = s_keys[lane_base + 2u];
        uint k3 = s_keys[lane_base + 3u];
        uint v0 = s_vals[lane_base + 0u];
        uint v1 = s_vals[lane_base + 1u];
        uint v2 = s_vals[lane_base + 2u];
        uint v3 = s_vals[lane_base + 3u];

        uint b0 = (k0 >> sub_shift) & 3u;
        uint b1 = (k1 >> sub_shift) & 3u;
        uint b2 = (k2 >> sub_shift) & 3u;
        uint b3 = (k3 >> sub_shift) & 3u;

        uint4 cnt = uint4(0u, 0u, 0u, 0u);
        uint o0 = select_bucket(cnt, b0);
        cnt += uint4((b0 == 0u) ? 1u : 0u, (b0 == 1u) ? 1u : 0u, (b0 == 2u) ? 1u : 0u, (b0 == 3u) ? 1u : 0u);
        uint o1 = select_bucket(cnt, b1);
        cnt += uint4((b1 == 0u) ? 1u : 0u, (b1 == 1u) ? 1u : 0u, (b1 == 2u) ? 1u : 0u, (b1 == 3u) ? 1u : 0u);
        uint o2 = select_bucket(cnt, b2);
        cnt += uint4((b2 == 0u) ? 1u : 0u, (b2 == 1u) ? 1u : 0u, (b2 == 2u) ? 1u : 0u, (b2 == 3u) ? 1u : 0u);
        uint o3 = select_bucket(cnt, b3);
        cnt += uint4((b3 == 0u) ? 1u : 0u, (b3 == 1u) ? 1u : 0u, (b3 == 2u) ? 1u : 0u, (b3 == 3u) ? 1u : 0u);

        uint4 wave_prefix =
            uint4(WavePrefixSum(cnt.x), WavePrefixSum(cnt.y), WavePrefixSum(cnt.z), WavePrefixSum(cnt.w));
        uint4 wave_tot = uint4(WaveActiveSum(cnt.x), WaveActiveSum(cnt.y), WaveActiveSum(cnt.z), WaveActiveSum(cnt.w));
        if (lane_id == 0u) {
            s_wave_bucket_scan[wave_id] = wave_tot;
        }
        GroupMemoryBarrierWithGroupSync();

        if (local_id < wave_size) {
            uint4 running = uint4(0u, 0u, 0u, 0u);
            for (uint base_w = 0u; base_w < num_waves; base_w += wave_size) {
                uint w = base_w + lane_id;
                uint4 w_tot = (w < num_waves) ? s_wave_bucket_scan[w] : uint4(0u, 0u, 0u, 0u);
                uint4 w_pref =
                    uint4(WavePrefixSum(w_tot.x), WavePrefixSum(w_tot.y), WavePrefixSum(w_tot.z), WavePrefixSum(w_tot.w));
                uint4 chunk_tot =
                    uint4(WaveActiveSum(w_tot.x), WaveActiveSum(w_tot.y), WaveActiveSum(w_tot.z), WaveActiveSum(w_tot.w));
                if (w < num_waves) {
                    s_wave_bucket_scan[w] = running + w_pref;
                }
                running += chunk_tot;
            }
            if (local_id == 0u) {
                s_bucket_bases = uint4(0u, running.x, running.x + running.y, running.x + running.y + running.z);
            }
        }
        GroupMemoryBarrierWithGroupSync();

        uint4 thread_base = s_bucket_bases + s_wave_bucket_scan[wave_id] + wave_prefix;
        uint dst0 = select_bucket(thread_base, b0) + o0;
        uint dst1 = select_bucket(thread_base, b1) + o1;
        uint dst2 = select_bucket(thread_base, b2) + o2;
        uint dst3 = select_bucket(thread_base, b3) + o3;

        s_keys[dst0] = k0;
        s_vals[dst0] = v0;
        s_keys[dst1] = k1;
        s_vals[dst1] = v1;
        s_keys[dst2] = k2;
        s_vals[dst2] = v2;
        s_keys[dst3] = k3;
        s_vals[dst3] = v3;
        GroupMemoryBarrierWithGroupSync();
    }

    [unroll] for (uint m = 0u; m < 4u; ++m) {
        uint r = local_id + (m << 8u);
        if (r < tile_valid_count) {
            uint d = (s_keys[r] >> push.shift) & 0xFFu;
            if (r == 0u || (((s_keys[r - 1u] >> push.shift) & 0xFFu) != d)) {
                s_digit_start[d] = r;
            }
        }
    }
    GroupMemoryBarrierWithGroupSync();

    [unroll] for (uint w = 0u; w < 4u; ++w) {
        uint r = local_id + (w << 8u);
        if (r < tile_valid_count) {
            uint key = s_keys[r];
            uint val = s_vals[r];
            uint d = (key >> push.shift) & 0xFFu;
            uint out_idx = s_global_off[d] + (r - s_digit_start[d]);
            keys_out[out_idx] = key;
            vals_out[out_idx] = val;
        }
    }
}
