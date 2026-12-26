/**
 * synthetic_traffic.cpp -- Standalone synthetic traffic injection for Garnet
 *
 * Adapted from gem5 Ruby Tester (Wisconsin Multifacet Project).
 * Supports 8 traffic patterns: uniform random, bit-complement, tornado,
 * neighbor, transpose, bit-reverse, bit-rotation, shuffle.
 * No coherence protocol needed -- pure network-layer injection.
 */

#include "zsim_trace_api.h"
#include "garnet_network.h"
#include <cstdarg>
#include <fstream>
#include <sstream>

int zsim_synthetic_traffic(const char* cfgPath,
                           const char* topology, const char* routing,
                           uint32_t rows, uint32_t cols,
                           int trafficPattern, double injectionRate,
                           uint64_t numPackets, int warmupPackets,
                           uint32_t routerLat, uint32_t linkLat,
                           uint32_t vcsPerVnet, uint32_t buffersPerVc,
                           double clockMhz, uint32_t flitSizeBits) {
    SyntheticTrafficResult result;
    int rc = zsim_synthetic_traffic_ex(topology, routing, rows, cols,
                                        trafficPattern, injectionRate,
                                        numPackets, warmupPackets,
                                        routerLat, linkLat,
                                        vcsPerVnet, buffersPerVc,
                                        clockMhz, flitSizeBits, &result);
    printf("\n-- Synthetic Traffic Results --\n");
    printf("  Delivered:      %lu packets\n", result.totalPackets);
    printf("  Total cycles:   %lu\n", result.totalCycles);
    printf("  Avg latency:    %.1f cycles\n", result.avgLatency);
    printf("  Min latency:    %lu cycles\n", result.minLatency);
    printf("  Max latency:    %lu cycles\n", result.maxLatency);
    printf("  Throughput:     %.6f pkt/cycle/node\n", result.throughput);
    return rc;
}

static bool s_synth_buffers_rtt = false;   // (1.12.233)
void zsim_synthetic_traffic_buffers_rtt(bool on) { s_synth_buffers_rtt = on; }
/* (unreleased): the CUSTOM topology file of the synthetic network. zsim_synthetic_traffic_ex built every
 * network without it, so a CUSTOM run (a DRAM device's tier tree included) warned and measured a 2-D mesh. */
static std::string s_synth_topo_file;
void zsim_synthetic_traffic_topology_file(const char* path) { s_synth_topo_file = path ? path : ""; }
void zsim_synthetic_traffic_vc_queue(bool on) {   // (1.14.27): noc.vc_reuse: queue
#ifdef HAVE_GARNET
    gem5::ruby::garnet::g_vcQueue = on;
#endif
}

int zsim_synthetic_traffic_ex(const char* topology, const char* routing,
                              uint32_t rows, uint32_t cols,
                              int trafficPattern, double injectionRate,
                              uint64_t numPackets, int warmupPackets,
                              uint32_t routerLat, uint32_t linkLat,
                              uint32_t vcsPerVnet, uint32_t buffersPerVc,
                              double clockMhz, uint32_t flitSizeBits,
                              SyntheticTrafficResult* outResult) {

    NoCTopology topo = parseNoCTopology(topology);
    NoCRouting  rout = parseNoCRouting(routing);

    GarnetNetwork net(topo, rows, cols,
                      routerLat, linkLat,
                      true,  // cycle-accurate
                      rout, vcsPerVnet, buffersPerVc,
                      clockMhz, flitSizeBits,
                      topo == NoCTopology::CUSTOM ? s_synth_topo_file : std::string());
    net.setDepthPolicy(s_synth_buffers_rtt, nullptr, nullptr);   // (1.12.233)

#ifdef HAVE_GARNET
    auto result = net.runSyntheticTraffic(trafficPattern, injectionRate,
                                          numPackets, warmupPackets);

    if (outResult) {
        outResult->totalPackets = result.totalPackets;
        outResult->routerFlitTraversals = result.routerFlitTraversals;   // 1.11.94
        outResult->windowCycles = result.windowCycles;   // (unreleased)
        outResult->totalLatency = result.totalLatency;
        outResult->avgLatency = result.avgLatency;
        outResult->throughput = result.throughput;
        outResult->minLatency = result.minLatency;
        outResult->maxLatency = result.maxLatency;
        outResult->totalCycles = result.totalCycles;
        outResult->numNodes = result.numNodes;
        outResult->numRouters = result.numRouters;
        outResult->numRows = result.numRows;
        outResult->numCols = result.numCols;
        outResult->flitSizeBits = result.flitSizeBits;
        outResult->clockMhz = result.clockMhz;
        outResult->injectionRate = injectionRate;
    }

    return (result.totalPackets > 0) ? 0 : 1;
#else
    fprintf(stderr, "Error: synthetic traffic requires Garnet (HAVE_GARNET)\n");
    return 1;
#endif
}

/* (1.14.27): synthetic.pattern: schedule. The file, one entry per line, '#' starts a comment:
 *   phase <name> [fixed ns]      transfers that start together, after everything before them has arrived; a fixed time adds to the phase's
 *   endpoints_per_rank <n>       before the first phase: endpoints 0..n-1 are rank 0, and so on: what a DRAM bus on the way needs to know
 *   send <src> <dst> <bytes>     one transfer, endpoint to endpoint, a multiple of 64 bytes
 * A message carries 64 bytes and no header. */
static void schedFail(const char* file, int line, const char* fmt, ...) {
    fprintf(stderr, "[schedule] FATAL: %s line %d: ", file, line);
    va_list ap; va_start(ap, fmt); vfprintf(stderr, fmt, ap); va_end(ap);
    fprintf(stderr, "\n");
    exit(2);
}

int zsim_schedule_traffic(const char* scheduleFile, const char* topology, const char* routing, const char* topologyFile,
                          uint32_t rows, uint32_t cols, uint32_t routerLat, uint32_t linkLat,
                          uint32_t vcsPerVnet, uint32_t buffersPerVc, double clockMhz, uint32_t flitSizeBits) {
#ifdef HAVE_GARNET
    GarnetNetwork net(parseNoCTopology(topology), rows, cols, routerLat, linkLat, true, parseNoCRouting(routing), vcsPerVnet, buffersPerVc,
                      clockMhz, flitSizeBits, topologyFile ? topologyFile : "", "", 0, 512);
    net.setDepthPolicy(s_synth_buffers_rtt, nullptr, nullptr);
    const uint32_t N = net.getNumNodes();

    std::ifstream in(scheduleFile);
    if (!in.is_open()) { fprintf(stderr, "[schedule] FATAL: cannot open synthetic.schedule_file %s\n", scheduleFile); exit(2); }
    std::vector<GarnetNetwork::SchedulePhase> phases;
    std::string line;
    int no = 0, phaseLine = 0;
    uint32_t perRank = 0;
    auto whole = [&](const std::string& w, const char* what) -> uint64_t {
        char* end = nullptr;
        const unsigned long long v = strtoull(w.c_str(), &end, 10);
        if (w.empty() || w[0] < '0' || w[0] > '9' || *end) schedFail(scheduleFile, no, "%s must be a whole number, got '%s'", what, w.c_str());
        return v;
    };
    auto closePhase = [&]() { if (!phases.empty() && phases.back().sends.empty()) schedFail(scheduleFile, phaseLine, "phase '%s' has no transfer", phases.back().name.c_str()); };
    while (std::getline(in, line)) {
        no++;
        const size_t h = line.find('#');
        if (h != std::string::npos) line.resize(h);
        std::istringstream ws(line);
        std::vector<std::string> t;
        for (std::string w; ws >> w;) t.push_back(w);
        if (t.empty()) continue;
        if (t[0] == "phase" && (t.size() == 2 || t.size() == 3)) {
            closePhase();
            GarnetNetwork::SchedulePhase p;
            p.name = t[1];
            if (t.size() == 3) {
                char* end = nullptr;
                p.fixedNs = strtod(t[2].c_str(), &end);
                if (*end || !std::isfinite(p.fixedNs) || p.fixedNs < 0) schedFail(scheduleFile, no, "a phase's fixed time is a number of ns, 0 or more, got '%s'", t[2].c_str());
            }
            phases.push_back(p);
            phaseLine = no;
        } else if (t[0] == "endpoints_per_rank" && t.size() == 2) {
            const uint64_t v = whole(t[1], "the endpoints of a rank");
            if (v == 0 || (N - 1) / v > 254) schedFail(scheduleFile, no, "the endpoints of a rank must be above 0 and give at most 255 ranks, got %llu", (unsigned long long)v);
            if (!phases.empty() || perRank) schedFail(scheduleFile, no, "'endpoints_per_rank' comes once, before the first 'phase' line");
            perRank = (uint32_t)v;
        } else if (t[0] == "send" && t.size() == 4) {
            if (phases.empty()) schedFail(scheduleFile, no, "a transfer before the first 'phase' line");
            const uint64_t s = whole(t[1], "the source"), d = whole(t[2], "the destination"), b = whole(t[3], "the bytes");
            if (s >= N || d >= N) schedFail(scheduleFile, no, "endpoint %llu does not exist (the network has %u, 0 to %u)", (unsigned long long)(s >= N ? s : d), N, N - 1);
            if (s == d) schedFail(scheduleFile, no, "endpoint %llu sends to itself", (unsigned long long)s);
            if (b == 0 || b % 64) schedFail(scheduleFile, no, "the bytes must be a multiple of 64 above 0, got %llu", (unsigned long long)b);
            phases.back().sends.push_back({(uint32_t)s, (uint32_t)d, b});
        } else {
            schedFail(scheduleFile, no, "expected 'phase <name> [fixed ns]', 'send <source> <destination> <bytes>' or 'endpoints_per_rank <n>', got '%s'", line.c_str());
        }
    }
    if (phases.empty()) schedFail(scheduleFile, no, "the schedule is empty");
    closePhase();
    if (!perRank && topologyFile && *topologyFile) {
        std::ifstream tf(topologyFile);
        for (std::string l; std::getline(tf, l);)
            if (l.compare(0, 4, "bus ") == 0) {
                printf("[schedule] note: the network has a DRAM bus, but the schedule gives no 'endpoints_per_rank': the bus's burst spacing, rank switch and refresh do not apply\n");
                break;
            }
    }

    const auto r = net.runSchedule(phases, perRank);
    double ns = 0, fixed = 0;
    uint64_t cyc = 0;
    printf("\n-- Schedule Results --\n  %-24s %9s %12s %12s %14s %10s\n", "phase", "transfers", "bytes", "cycles", "ns", "fixed ns");
    for (const auto& p : phases) {
        const double t = p.cycles * 1000.0 / clockMhz;
        printf("  %-24s %9zu %12lu %12lu %14.3f %10.3f\n", p.name.c_str(), p.sends.size(), p.bytes, p.cycles, t, p.fixedNs);
        ns += t; fixed += p.fixedNs; cyc += p.cycles;
    }
    printf("  Endpoints: %u, phases: %zu, messages: %lu of 64 bytes, network clock: %.3f MHz, flit: %u bits\n", N, phases.size(), r.messages, clockMhz, flitSizeBits);
    printf("  Delivered: %lu source-destination pairs, %lu with the wrong bytes, %lu messages left in the network\n", r.pairs, r.wrongPairs, r.left);
    if (!r.done) { printf("  The schedule did not complete; no total time.\n"); fprintf(stderr, "[schedule] FATAL: not every byte arrived\n"); return 3; }
    printf("  Total time: %.3f ns (%lu network cycles and %.3f ns fixed)\n", ns + fixed, cyc, fixed);
    return 0;
#else
    fprintf(stderr, "Error: synthetic traffic requires Garnet (HAVE_GARNET)\n");
    return 1;
#endif
}
