#include "abi.hlsli"

struct Push {
    uint count;
    uint groups_x;
    uint write_sums;
    uint write_total;
};
PUSH_CONSTANTS(Push, push);

READ_BUFFER(0, uint, src);
RW_BUFFER(1, uint, dst_excl);
RW_BUFFER(2, uint, block_sums);

groupshared uint s_wave_totals[64];

[numthreads(256, 1, 1)] void main(uint3 group_id : SV_GroupID, uint local_id : SV_GroupIndex) {
    uint tile = group_id.x + group_id.y * push.groups_x;
    if (push.count == 0u) {
        if (tile == 0u && local_id == 0u && push.write_total != 0u) {
            dst_excl[0] = 0u;
        }
        return;
    }
    uint num_tiles = (push.count + 1023u) >> 10u;
    if (tile >= num_tiles) {
        return;
    }

    uint base = (tile << 10u) + (local_id << 2u);
    uint v0 = (base + 0u < push.count) ? src[base + 0u] : 0u;
    uint v1 = (base + 1u < push.count) ? src[base + 1u] : 0u;
    uint v2 = (base + 2u < push.count) ? src[base + 2u] : 0u;
    uint v3 = (base + 3u < push.count) ? src[base + 3u] : 0u;

    uint s0 = 0u;
    uint s1 = v0;
    uint s2 = s1 + v1;
    uint s3 = s2 + v2;
    uint lane_sum = s3 + v3;

    uint wave_size = WaveGetLaneCount();
    uint lane_id = WaveGetLaneIndex();
    uint wave_id = local_id / wave_size;
    uint num_waves = (256u + wave_size - 1u) / wave_size;

    uint wave_prefix = WavePrefixSum(lane_sum);
    uint wave_total = WaveActiveSum(lane_sum);
    if (lane_id == 0u) {
        s_wave_totals[wave_id] = wave_total;
    }
    GroupMemoryBarrierWithGroupSync();

    if (local_id < wave_size) {
        uint running = 0u;
        for (uint base_w = 0u; base_w < num_waves; base_w += wave_size) {
            uint w = base_w + lane_id;
            uint w_total = (w < num_waves) ? s_wave_totals[w] : 0u;
            uint w_prefix = WavePrefixSum(w_total);
            uint chunk_sum = WaveActiveSum(w_total);
            if (w < num_waves) {
                s_wave_totals[w] = running + w_prefix;
            }
            running += chunk_sum;
        }
        if (local_id == 0u) {
            if (push.write_sums != 0u) {
                block_sums[tile] = running;
            }
            if (push.write_total != 0u && tile == num_tiles - 1u) {
                dst_excl[push.count] = running;
            }
        }
    }
    GroupMemoryBarrierWithGroupSync();

    uint lane_prefix = s_wave_totals[wave_id] + wave_prefix;
    if (base + 0u < push.count) {
        dst_excl[base + 0u] = lane_prefix + s0;
    }
    if (base + 1u < push.count) {
        dst_excl[base + 1u] = lane_prefix + s1;
    }
    if (base + 2u < push.count) {
        dst_excl[base + 2u] = lane_prefix + s2;
    }
    if (base + 3u < push.count) {
        dst_excl[base + 3u] = lane_prefix + s3;
    }
}
