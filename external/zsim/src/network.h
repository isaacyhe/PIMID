/** $lic$
 * Copyright (C) 2012-2015 by Massachusetts Institute of Technology
 * Copyright (C) 2010-2013 by The Board of Trustees of Stanford University
 *
 * This file is part of zsim.
 *
 * zsim is free software; you can redistribute it and/or modify it under the
 * terms of the GNU General Public License as published by the Free Software
 * Foundation, version 2.
 *
 * If you use this software in your research, we request that you reference
 * the zsim paper ("ZSim: Fast and Accurate Microarchitectural Simulation of
 * Thousand-Core Systems", Sanchez and Kozyrakis, ISCA-40, June 2013) as the
 * source of the simulator in any publications that use this software, and that
 * you send us a citation of your work.
 *
 * zsim is distributed in the hope that it will be useful, but WITHOUT ANY
 * WARRANTY; without even the implied warranty of MERCHANTABILITY or FITNESS
 * FOR A PARTICULAR PURPOSE. See the GNU General Public License for more
 * details.
 *
 * You should have received a copy of the GNU General Public License along with
 * this program. If not, see <http://www.gnu.org/licenses/>.
 */

#ifndef NETWORK_H_
#define NETWORK_H_

/* Network model base class and simple fixed-delay implementation.
 *
 * Network: Simple fixed-delay model that parses delays from a file.
 * Derived classes (e.g., GarnetNetwork) can provide topology-aware latencies.
 * There is no contention modeling or even support for serialization latency.
 * This is a basic model that should be extended as appropriate.
 */

#include <cstdint>
#include <string>
#include <unordered_map>

class Network {
    protected:
        std::unordered_map<std::string, uint32_t> delayMap;

        // Protected default constructor for derived classes
        Network() {}

    public:
        explicit Network(const char* filename);
        virtual ~Network() {}

        // Returns round-trip time between src and dst in cycles
        virtual uint32_t getRTT(const char* src, const char* dst);
        // Round trip of a cache request: a small request there, a cache line back
        virtual uint32_t getLineRTT(const char* src, const char* dst) { return getRTT(src, dst); }
};

#endif  // NETWORK_H_

