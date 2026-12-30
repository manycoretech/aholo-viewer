#include "abi.hlsli"

struct Push {
    uint count;
    uint num_tiles;
    uint shift;
    uint groups_x;
};
PUSH_CONSTANTS(Push, push);

READ_BUFFER(0, uint, keys_in);
RW_BUFFER(1, uint, tile_hist);

groupshared uint local_hist[256];

[numthreads(256, 1, 1)] void main(uint3 group_id : SV_GroupID, uint local_id : SV_GroupIndex) {
    uint tile = group_id.x + group_id.y * push.groups_x;
    if (tile >= push.num_tiles) {
        return;
    }

    local_hist[local_id] = 0u;
    GroupMemoryBarrierWithGroupSync();

    uint tile_base = tile << 10u;
    [unroll] for (uint k = 0u; k < 4u; ++k) {
        uint idx = tile_base + local_id + (k << 8u);
        if (idx < push.count) {
            uint digit = (keys_in[idx] >> push.shift) & 0xFFu;
            InterlockedAdd(local_hist[digit], 1u);
        }
    }
    GroupMemoryBarrierWithGroupSync();

    tile_hist[local_id * push.num_tiles + tile] = local_hist[local_id];
}
