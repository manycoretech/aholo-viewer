#include "candidates.hlsli"

PUSH_CONSTANTS(CandidateParameters, parameters);
READ_BUFFER(0, Gaussian, gaussians);
READ_BUFFER(1, uint, offsets);
RW_BUFFER(2, uint, heads);
RW_BUFFER(3, uint, indices);

[numthreads(LINEAR_GROUP_SIZE, 1, 1)] void main(uint3 thread_id : SV_DispatchThreadID) {
    uint index = linear_index(thread_id, parameters.groups_x);
    if (index >= parameters.count) {
        return;
    }
    int3 first, last;
    if (!candidate_range(gaussians[index], parameters, first, last)) {
        return;
    }
    uint result_index = (CANDIDATE_MODE & 2) != 0 ? index + parameters.first_point : index;
    if ((CANDIDATE_MODE & 1) == 0) {
        for (int z = first.z; z <= last.z; ++z) {
            for (int y = first.y; y <= last.y; ++y) {
                for (int x = first.x; x <= last.x; ++x) {
                    uint bin = x + y * parameters.nx + z * parameters.nx * parameters.ny;
                    uint offset;
                    InterlockedAdd(heads[bin], 1, offset);
                    indices[offsets[bin] + offset] = result_index;
                }
            }
        }
        return;
    }
    for (int z = first.z; z <= last.z; ++z) {
        for (int y = first.y; y <= last.y; ++y) {
            uint begin, end;
            if (!candidate_row(parameters, first, last, y, z, begin, end)) {
                continue;
            }
            for (uint global_bin = begin; global_bin < end; ++global_bin) {
                uint bin = global_bin - parameters.first_bin;
                uint offset;
                InterlockedAdd(heads[bin], 1, offset);
                indices[offsets[bin] + offset] = result_index;
            }
        }
    }
}
