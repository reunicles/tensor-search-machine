// Checks that the PULP iDMA backend can drive the AWS F2 host interface (PCIM).
//
// The backend copies random blocks inside one simulated memory. Every burst it
// issues is checked against the published PCIM rules, and the final memory is
// compared with a plain memmove of the same copies.
//
// Usage: check <read delay> <write delay> <stall percent> <copies> <blocks> <reads>
//   delays in cycles, from a request to its answer
//   blocks 0 = random sizes and addresses, 1 = 64 KB aligned
//   reads  0 = up to 4 KB, 1 = at most 512 bytes, as PCIe usually allows

#include "Vdma.h"
#include "verilated.h"

#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <deque>
#include <set>
#include <string>
#include <vector>

constexpr int kBeat = 64;                // 512-bit data bus
constexpr uint64_t kPage = 4096;
constexpr uint64_t kHalf = 1 << 19;      // sources below, destinations above
constexpr long kMaxCycles = 5'000'000;
constexpr int kIncr = 1;
constexpr int kFullWidth = 6;            // 2^6 = 64 bytes per beat

struct Burst {
    uint64_t addr;
    int last_beat;
    int id;
    long ready_at;
    uint64_t beat_addr(int beat) const { return addr / kBeat * kBeat + uint64_t(beat) * kBeat; }
};

int main(int argc, char **argv) {
    if (argc != 7) {
        std::fprintf(stderr, "usage: see the top of check.cpp\n");
        return 2;
    }
    const int read_delay = std::atoi(argv[1]), write_delay = std::atoi(argv[2]);
    const int stall = std::atoi(argv[3]);
    const int copies = std::atoi(argv[4]);
    const bool aligned = std::atoi(argv[5]);
    const bool short_reads = std::atoi(argv[6]);

    std::srand(1);
    auto go = [&] { return std::rand() % 100 >= stall; };

    std::vector<uint8_t> memory(2 * kHalf), expected;
    for (auto &byte : memory) byte = std::rand();
    expected = memory;

    std::set<std::string> violations;
    long bursts = 0, bytes = 0, cycle = 0;
    int longest = 0;
    size_t most_reads = 0;               // reads waiting for data at the same time
    auto check_burst = [&](const std::string &channel, const Burst &b, int size, int type) {
        bursts++;
        longest = std::max(longest, b.last_beat + 1);
        if (size != kFullWidth) violations.insert(channel + ": beat narrower than 512 bits");
        if (type != kIncr) violations.insert(channel + ": burst is not INCR");
        if (b.beat_addr(0) / kPage != b.beat_addr(b.last_beat) / kPage)
            violations.insert(channel + ": burst crosses a 4 KB boundary");
    };

    Vdma dma;
    dma.rst_ni = 0;
    for (int i = 0; i < 5; i++) {
        dma.clk_i = 0; dma.eval();
        dma.clk_i = 1; dma.eval();
    }
    dma.rst_ni = 1;
    dma.rsp_ready_i = 1;
    dma.req_last_i = 1;
    dma.req_src_burst_i = dma.req_dst_burst_i = kIncr;
    dma.req_src_reduce_len_i = short_reads;
    dma.req_src_max_llen_i = 3;          // 2^3 beats of 64 bytes

    std::deque<Burst> reads, writes;
    std::deque<long> acks;               // cycle at which each write response is due
    int read_beat = 0, write_beat = 0, sent = 0, done = 0;
    bool request = false, read_valid = false, ack_valid = false;
    uint64_t source = 0, dest = 0, length = 0;

    while (done < copies && cycle < kMaxCycles) {
        if (!request && sent < copies) {
            length = aligned ? 65536 : 1 + std::rand() % 20000;
            source = aligned ? 0 : std::rand() % 400000;
            dest = kHalf + (aligned ? 0 : std::rand() % 400000);
            request = true;
        }

        // Drive the inputs for this cycle.
        dma.req_valid_i = request;
        dma.req_length_i = length;
        dma.req_src_addr_i = source;
        dma.req_dst_addr_i = dest;
        dma.axi_ar_ready_i = go();
        dma.axi_aw_ready_i = go();
        dma.axi_w_ready_i = !writes.empty() && go();
        if (!read_valid && !reads.empty() && reads[0].ready_at <= cycle && go()) read_valid = true;
        dma.axi_r_valid_i = read_valid;
        if (read_valid) {
            std::memcpy(&dma.axi_r_data_i, &memory[reads[0].beat_addr(read_beat)], kBeat);
            dma.axi_r_last_i = read_beat == reads[0].last_beat;
            dma.axi_r_id_i = reads[0].id;
        }
        if (!ack_valid && !acks.empty() && acks[0] <= cycle) ack_valid = true;
        dma.axi_b_valid_i = ack_valid;
        dma.clk_i = 0;
        dma.eval();

        // Sample the handshakes, then apply them after the clock edge.
        const bool took_request = request && dma.req_ready_o;
        const bool took_read = read_valid && dma.axi_r_ready_o;
        const bool took_ack = ack_valid && dma.axi_b_ready_o;
        const bool new_read = dma.axi_ar_valid_o && dma.axi_ar_ready_i;
        const bool new_write = dma.axi_aw_valid_o && dma.axi_aw_ready_i;
        const bool new_data = dma.axi_w_valid_o && dma.axi_w_ready_i;
        const bool finished = dma.rsp_valid_o;
        const Burst read{dma.axi_ar_addr_o, dma.axi_ar_len_o, dma.axi_ar_id_o, cycle + read_delay};
        const Burst write{dma.axi_aw_addr_o, dma.axi_aw_len_o, dma.axi_aw_id_o, cycle};

        if (finished && dma.rsp_error_o) violations.insert("engine reported an error");
        if (new_read) {
            check_burst("read", read, dma.axi_ar_size_o, dma.axi_ar_burst_o);
            if (short_reads && read.last_beat > 7) violations.insert("read: longer than 512 bytes");
        }
        if (new_write) {
            check_burst("write", write, dma.axi_aw_size_o, dma.axi_aw_burst_o);
            if (dma.axi_aw_atop_o) violations.insert("write: atomic operation");
        }
        if (new_data) {
            const Burst &b = writes[0];
            const uint64_t strobe = dma.axi_w_strb_o, lowest = strobe & -strobe;
            if (!strobe || ((strobe + lowest) & strobe))
                violations.insert("write: byte enables are not contiguous");
            if (~strobe && write_beat != 0 && write_beat != b.last_beat)
                violations.insert("write: partial beat inside a burst");
            if ((write_beat == b.last_beat) != bool(dma.axi_w_last_o))
                violations.insert("write: last flag on the wrong beat");
            uint8_t data[kBeat];
            std::memcpy(data, &dma.axi_w_data_o, kBeat);
            for (int i = 0; i < kBeat; i++)
                if (strobe >> i & 1) {
                    memory[b.beat_addr(write_beat) + i] = data[i];
                    bytes++;
                }
            if (write_beat++ == b.last_beat) {
                writes.pop_front();
                write_beat = 0;
                acks.push_back(cycle + write_delay);
            }
        }

        dma.clk_i = 1;
        dma.eval();
        cycle++;

        if (took_request) {
            std::memmove(&expected[dest], &expected[source], length);
            request = false;
            sent++;
        }
        if (took_read) {
            read_valid = false;
            if (read_beat++ == reads[0].last_beat) {
                reads.pop_front();
                read_beat = 0;
            }
        }
        if (took_ack) {
            ack_valid = false;
            acks.pop_front();
        }
        if (new_read) reads.push_back(read);
        most_reads = std::max(most_reads, reads.size());
        if (new_write) writes.push_back(write);
        if (finished) done++;
    }

    const bool same = memory == expected;
    std::printf("delay %d/%d, stall %2d%%: %d of %d copies, data %s, %ld bursts (longest %d beats), "
                "up to %zu reads in flight, %zu rule violations, %.1f of 64 bytes per cycle\n",
                read_delay, write_delay, stall, done, copies, same ? "correct" : "WRONG", bursts, longest,
                most_reads, violations.size(), double(bytes) / cycle);
    for (const auto &v : violations) std::printf("  %s\n", v.c_str());
    return same && done == copies && violations.empty() ? 0 : 1;
}
