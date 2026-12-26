/**
 * @file Message.hh
 * @brief Abstract message class for network communication
 */

#ifndef __GARNET_COMPAT_MEM_RUBY_SLICC_INTERFACE_MESSAGE_HH__
#define __GARNET_COMPAT_MEM_RUBY_SLICC_INTERFACE_MESSAGE_HH__

#include <algorithm>
#include <utility>
#include <cstdint>
#include <iostream>
#include <memory>
#include <vector>

#include "base/types.hh"
#include "../common/MachineID.hh"
#include "../common/NetDest.hh"
#include "../common/TypeDefines.hh"

namespace gem5 {
namespace ruby {

// Forward declarations
class Message;
struct Packet;
class WriteMask;

// Message pointer type
using MsgPtr = std::shared_ptr<Message>;

// Packet stub for functional access (not used in standalone mode)
struct Packet {
    uint64_t addr;
    uint8_t* data;
    size_t size;
};

// WriteMask stub
class WriteMask {
public:
    bool empty() const { return true; }
    void clear() {}
};

/**
 * Message - abstract base class for all network messages
 */
class Message {
public:
    Message(Tick curTime = 0)
        : time_(curTime), lastEnqueueTime_(curTime), delayedTicks_(0) {}

    virtual ~Message() = default;

    // Clone the message
    virtual MsgPtr clone() const = 0;

    // Print for debugging
    virtual void print(std::ostream& out) const = 0;

    // Get message type name
    virtual const char* getTypeName() const { return "Message"; }

    // Message timing
    Tick getTime() const { return time_; }
    void setTime(Tick t) { time_ = t; }

    Tick getLastEnqueueTime() const { return lastEnqueueTime_; }
    void setLastEnqueueTime(Tick t) { lastEnqueueTime_ = t; }

    Tick getDelayedTicks() const { return delayedTicks_; }
    void setDelayedTicks(Tick t) { delayedTicks_ = t; }

    // Destination handling
    virtual const NetDest& getDestination() const {
        static NetDest empty;
        return empty;
    }

    virtual NetDest& getDestination() {
        static NetDest empty;
        return empty;
    }

    // Message size type (for bandwidth calculation)
    virtual MessageSizeType getMessageSize() const {
        return MessageSizeType::Control; // Default control message
    }

    virtual uint32_t getBusTag() const { return 0; }
    virtual bool hasBusSchedule() const { return false; }

    // Functional access (for debugging)
    virtual bool functionalRead(Packet* pkt) { return false; }
    virtual bool functionalRead(Packet* pkt, WriteMask& mask) { return false; }
    virtual bool functionalWrite(Packet* pkt) { return false; }
    virtual bool functionalWrite(Packet* pkt, WriteMask& mask) { return false; }

protected:
    Tick time_;
    Tick lastEnqueueTime_;
    Tick delayedTicks_;
};

inline std::ostream& operator<<(std::ostream& out, const Message& msg) {
    msg.print(out);
    return out;
}

/**
 * SimpleMessage - basic message implementation for testing
 */
class SimpleMessage : public Message {
public:
    SimpleMessage(NodeID src = 0, NodeID dst = 0,
                  MessageSizeType size = MessageSizeType::Data,
                  Tick curTime = 0)
        : Message(curTime), src_(src), sizeType_(size) {
        dest_.add(dst);
    }

    MsgPtr clone() const override {
        return std::make_shared<SimpleMessage>(*this);
    }

    void print(std::ostream& out) const override {
        out << "SimpleMessage [src=" << src_ << ", dest=" << dest_
            << ", sizeType=" << static_cast<int>(sizeType_) << "]";
    }

    const char* getTypeName() const override { return "SimpleMessage"; }

    const NetDest& getDestination() const override { return dest_; }
    NetDest& getDestination() override { return dest_; }

    MessageSizeType getMessageSize() const override { return sizeType_; }

    NodeID getSource() const { return src_; }

    void setTag(uint64_t t) { tag_ = t; }
    uint64_t getTag() const { return tag_; }
    /* (1.14.21): what a DRAM bus needs to know about the message: bits 0-1 the data direction (0 none, 1 read data,
     * 2 write data), bits 8-15 the rank the burst belongs to plus one (0 = unknown), bits 16-23 the independent lane
     * (pseudo-channel) of the bus it uses. 0 = a message no bus rule applies to. */
    void setBusTag(uint32_t t) { busTag_ = t; }
    uint32_t getBusTag() const override { return busTag_; }

    /* (1.14.27): end-to-end bus path reservation schedule (router id -> crossing ticks per flit). */
    struct BusSchedule {
        struct Hop {
            int routerId = -1;
            int firstBurst = 0;   // (1.14.34): the first flit that starts a data burst on this bus
            int64_t off = 0;      // (1.14.34)
            std::vector<uint64_t> ticks, latest;
        };
        std::vector<Hop> hops;
        uint64_t toFirstBus = 0;   // (1.14.34): ticks from the line's entry into the network to its first bus
        const Hop* hopAt(int rid) const {
            for (const auto& h : hops) {
                if (h.routerId == rid) return &h;
            }
            return nullptr;
        }
        const std::vector<uint64_t>* forRouter(int rid) const {
            for (const auto& h : hops) {
                if (h.routerId == rid) return &h.ticks;
            }
            return nullptr;
        }
        /* (1.14.34): Hop::latest = the latest tick at which each flit can cross and every burst of the line from it on still keeps its
         * slot, on this bus and on those behind it (one flit per tick). A head flit that starts no burst here is as urgent as the
         * data behind it, and as its own burst on a later bus. off: ticks from the bus before to this one */
        void setLatest() {
            for (size_t k = hops.size(); k-- > 0;) {
                Hop& h = hops[k];
                const size_t F = h.ticks.size();
                h.latest = h.ticks;
                for (size_t f = F; f-- > 0;) {
                    uint64_t u = f < (size_t)h.firstBurst ? UINT64_MAX : h.ticks[f];
                    if (f + 1 < F) u = std::min<uint64_t>(u, h.latest[f + 1] - 1);
                    if (k + 1 < hops.size() && f < hops[k + 1].latest.size()) u = std::min<uint64_t>(u, hops[k + 1].latest[f] - (uint64_t)hops[k + 1].off);
                    h.latest[f] = u == UINT64_MAX ? h.ticks[f] : std::max<uint64_t>(u, h.ticks[f]);
                }
            }
        }
        /* (1.14.34): the routers without a bus on the way, each with the index of the next hop behind it and the ticks from there
         * to that bus; shared by the lines of a route */
        struct Between { int routerId; int hop; int64_t toBus; };
        std::shared_ptr<const std::vector<Between>> between;
        /* the latest tick at which flit f can leave router rid so that the line keeps its slots on the next bus */
        bool nextTick(int rid, int flit, uint64_t& tick) const {
            if (!between) return false;
            for (const auto& b : *between) {
                if (b.routerId != rid) continue;
                const Hop& h = hops[(size_t)b.hop];
                if (flit < 0 || (size_t)flit >= h.latest.size()) return false;
                const uint64_t u = h.latest[(size_t)flit], d = b.toBus > 0 ? (uint64_t)b.toBus : 0;
                tick = u > d ? u - d : 0;
                return true;
            }
            return false;
        }
    };
    void setBusSchedule(std::shared_ptr<const BusSchedule> s) { busSched_ = std::move(s); }
    const std::shared_ptr<const BusSchedule>& getBusSchedule() const { return busSched_; }
    bool hasBusSchedule() const override { return busSched_ != nullptr; }

private:
    uint32_t busTag_ = 0;
    std::shared_ptr<const BusSchedule> busSched_;
    NodeID src_;
    NetDest dest_;
    MessageSizeType sizeType_;
    uint64_t tag_ = 0;  // opaque tag for request matching
};

} // namespace ruby
} // namespace gem5

#endif // __GARNET_COMPAT_MEM_RUBY_SLICC_INTERFACE_MESSAGE_HH__
