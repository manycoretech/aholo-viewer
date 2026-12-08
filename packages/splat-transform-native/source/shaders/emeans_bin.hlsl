#include "abi.hlsli"

struct Parameters {
    uint count;
    uint first;
    uint scatter;
};
PUSH_CONSTANTS(Parameters, parameters);
READ_BUFFER(0, uint, labels);
RW_BUFFER(1, uint, bins);
RW_BUFFER(2, uint, members);

[numthreads(128, 1, 1)] void main(uint3 thread_id : SV_DispatchThreadID) {
    uint row = thread_id.x;
    if (row < parameters.count) {
        uint entry = labels[parameters.first + row];
        if (parameters.scatter == 0) {
            InterlockedAdd(bins[2 * entry], 1);
        } else {
            uint position;
            InterlockedAdd(bins[2 * entry + 1], 1, position);
            members[position] = row;
        }
    }
}
