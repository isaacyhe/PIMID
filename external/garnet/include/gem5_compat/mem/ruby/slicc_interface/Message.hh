/**
 * @file Message.hh
 * @brief Abstract message class for network communication
 */

#ifndef __GARNET_COMPAT_MEM_RUBY_SLICC_INTERFACE_MESSAGE_HH__
#define __GARNET_COMPAT_MEM_RUBY_SLICC_INTERFACE_MESSAGE_HH__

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
            std::vector<uint64_t> ticks;
        };
        std::vector<Hop> hops;
        const std::vector<uint64_t>* forRouter(int rid) const {
            for (const auto& h : hops) {
                if (h.routerId == rid) return &h.ticks;
            }
            return nullptr;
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
