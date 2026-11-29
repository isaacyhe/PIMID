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

#include "core_recorder.h"
#include "timing_event.h"
#include "zsim.h"

#define DEBUG_MSG(args...)
//#define DEBUG_MSG(args...) info(args)

class TimingCoreEvent : public TimingEvent {
    private:
        uint64_t origStartCycle;
        uint64_t startCycle;
        CoreRecorder* cRec;

    public:
        //NOTE: Only the first TimingCoreEvent after a thread join needs to be in a domain, hence the default parameter. Because these are inherently sequential and have a fixed delay, subsequent events can inherit the parent's domain, reducing domain xings and improving slack and performance
        /* 1.11.97: the 32-bit postDelay cannot carry a 64-bit delay; a delay that
         * does not fit is a bookkeeping error (a cursor behind its last
         * response), and it fails HERE instead of as a 2^32-cycle event. */
        static uint32_t checkedDelay(uint64_t d) { if (unlikely(d > 0xFFFFFFFFULL)) panic("TimingCoreEvent: delay %lu does not fit 32 bits (a core cursor behind its last response)", (unsigned long)d); return (uint32_t)d; }
        TimingCoreEvent(uint64_t _delay, uint64_t _origStartCycle, CoreRecorder* _cRec, int32_t domain = -1) : TimingEvent(0, checkedDelay(_delay), domain), origStartCycle(_origStartCycle), cRec(_cRec) {}

        void simulate(uint64_t _startCycle) {
            startCycle = _startCycle;
            cRec->reportEventSimulated(this);
            done(startCycle);
        }

        friend class CoreRecorder;
};

CoreRecorder::CoreRecorder(uint32_t _domain, g_string& _name)
    : domain(_domain), name(_name + "-rec")
{
    prevRespEvent = nullptr;
    state = HALTED;
    gapCycles = 0;
    eventRecorder.setGapCycles(gapCycles);

    lastUnhaltedCycle = 0;
    totalGapCycles = 0;
    totalHaltedCycles = 0;
}


static bool joinqDbg() { static int v = getenv("PIMID_DEBUG_JOINQ") ? 1 : 0; return v; }

uint64_t CoreRecorder::notifyJoin(uint64_t curCycle) {
    if (joinqDbg()) fprintf(stderr, "[JOINQ %s] notifyJoin in curCycle=%lu state=%d gpc=%lu lastUnhalted=%lu prevRespCycle(pre)=%lu\n",
        name.c_str(), (unsigned long)curCycle, state, (unsigned long)zinfo->globPhaseCycles, (unsigned long)lastUnhaltedCycle, (unsigned long)prevRespCycle);
    if (ownClock) {   // (1.12.288): core_recorder.h
        if (state == HALTED) {
            curCycle = pimidHostToDev(zinfo->globPhaseCycles);   // start at the beginning of the phase, on this core's clock
            assert(lastUnhaltedCycle <= curCycle);
            totalHaltedCycles += curCycle - lastUnhaltedCycle;
        }
        state = RUNNING;
        return curCycle;
    }
    if (state == HALTED) {
        assert(!prevRespEvent);
        curCycle = zinfo->globPhaseCycles; //start at beginning of the phase

        totalGapCycles += gapCycles;
        gapCycles = 0;
        eventRecorder.setGapCycles(gapCycles);
        assert(lastUnhaltedCycle <= curCycle);
        totalHaltedCycles += curCycle - lastUnhaltedCycle;

        prevRespEvent = new (eventRecorder) TimingCoreEvent(0, curCycle, this, domain);
        prevRespCycle = curCycle;
        prevRespEvent->setMinStartCycle(curCycle);
        prevRespEvent->queue(curCycle);
        eventRecorder.setStartSlack(0);
        DEBUG_MSG("[%s] Joined, was HALTED, curCycle %ld halted %ld", name.c_str(), curCycle, totalHaltedCycles);
    } else if (state == DRAINING) {
        assert(curCycle >= zinfo->globPhaseCycles); //should not have gone out of sync...
        DEBUG_MSG("[%s] Joined, was DRAINING, curCycle %ld", name.c_str(), curCycle);
    } else {
        panic("[%s] Invalid state %d on join()", name.c_str(), state);
    }

    //Common actions
    state = RUNNING;
    return curCycle;
}


void CoreRecorder::notifyLeave(uint64_t curCycle) {
    if (joinqDbg()) fprintf(stderr, "[JOINQ %s] notifyLeave curCycle=%lu prevRespCycle=%lu gpc=%lu\n",
        name.c_str(), (unsigned long)curCycle, (unsigned long)prevRespCycle, (unsigned long)zinfo->globPhaseCycles);
    assert(state == RUNNING);
    state = DRAINING;
    if (ownClock) { ownLeaveCycle = curCycle; return; }   // (1.12.288): core_recorder.h
    assert(prevRespEvent);
    //Taper off the event
    // Cover delay to curCycle
    /* PIMID 1.11.96 (the weave assertion): a core cannot leave
     * before its last recorded memory response. The in-order core's issue
     * cursor can sit behind the response cycle of its last access (a miss
     * whose response outran the front-end), and a barrier/futex leave taken
     * at that cursor handed this taper a NEGATIVE delay, which the 32-bit
     * postDelay wrapped to ~2^32: "Queued event too far into the future".
     * The leave is taken at the response cycle; the core clamps its own
     * cursor the same way (InOrderCore::leave), this is the recorder's guard. */
    if (unlikely(curCycle < prevRespCycle)) {
        if (joinqDbg()) fprintf(stderr, "[JOINQ %s] notifyLeave curCycle=%lu < prevRespCycle=%lu: leaving at the response cycle\n", name.c_str(), (unsigned long)curCycle, (unsigned long)prevRespCycle);
        curCycle = prevRespCycle;
    }
    uint64_t delay = curCycle - prevRespCycle;
    TimingCoreEvent* ev = new (eventRecorder) TimingCoreEvent(delay, prevRespCycle-gapCycles, this);
    ev->setMinStartCycle(prevRespCycle);
    prevRespEvent->addChild(ev, eventRecorder);
    prevRespEvent = ev;
    prevRespCycle = curCycle;

    // Then put a zero-delay event that finishes the sequence
    ev = new (eventRecorder) TimingCoreEvent(0, prevRespCycle-gapCycles, this);
    ev->setMinStartCycle(prevRespCycle);
    prevRespEvent->addChild(ev, eventRecorder);
    prevRespEvent = ev;

    DEBUG_MSG("[%s] Left, curCycle %ld", name.c_str(), curCycle);
}

void CoreRecorder::recordAccess(uint64_t startCycle) {
    if (ownClock) panic("[%s] a timing record on a device element with its own clock: its caches and memory interfaces must not produce weave events (a timing cache in its hierarchy?) [(1.12.288)]", name.c_str());
    assert(eventRecorder.hasRecord());
    TimingRecord tr = eventRecorder.popRecord();
    TimingEvent* origPrevResp = prevRespEvent;

    if (joinqDbg())
        fprintf(stderr, "[JOINQ %s] recordAccess startCycle=%lu prevRespCycle=%lu diff=%ld state=%d reqCycle=%lu respCycle=%lu isGet=%d%s\n",
            name.c_str(), (unsigned long)startCycle, (unsigned long)prevRespCycle, (long)((int64_t)startCycle - (int64_t)prevRespCycle), state,
            (unsigned long)tr.reqCycle, (unsigned long)tr.respCycle, (int)IsGet(tr.type),
            (startCycle < prevRespCycle) ? " <<<VIOLATION" : "");
    assert(startCycle >= prevRespCycle);
    assert(tr.reqCycle >= startCycle);

    if (IsGet(tr.type)) {
        uint64_t delay = tr.reqCycle - prevRespCycle;
        if (unlikely((int64_t)delay < 0 || tr.reqCycle < startCycle || startCycle < prevRespCycle))
            fprintf(stderr, "[JOINQ %s] NEGATIVE delay at recordAccess(GET): startCycle=%lu reqCycle=%lu respCycle=%lu prevRespCycle=%lu state=%d addr=0x%lx\n", name.c_str(), (unsigned long)startCycle, (unsigned long)tr.reqCycle, (unsigned long)tr.respCycle, (unsigned long)prevRespCycle, state, (unsigned long)tr.addr);
        TimingEvent* ev = new (eventRecorder) TimingCoreEvent(delay, prevRespCycle - gapCycles, this);
        ev->setMinStartCycle(prevRespCycle);
        prevRespEvent->addChild(ev, eventRecorder)->addChild(tr.startEvent, eventRecorder);
        prevRespEvent = tr.endEvent;
        prevRespCycle = tr.respCycle;
        assert(prevRespEvent);
    } else {
        assert(IsPut(tr.type));
        // Link previous response and this req directly (don't even create a new event)
        if (unlikely(tr.reqCycle < prevRespCycle))
            fprintf(stderr, "[JOINQ %s] NEGATIVE delay at recordAccess(PUT): startCycle=%lu reqCycle=%lu respCycle=%lu prevRespCycle=%lu state=%d addr=0x%lx\n", name.c_str(), (unsigned long)startCycle, (unsigned long)tr.reqCycle, (unsigned long)tr.respCycle, (unsigned long)prevRespCycle, state, (unsigned long)tr.addr);
        DelayEvent* dr = new (eventRecorder) DelayEvent(tr.reqCycle - prevRespCycle);
        dr->setMinStartCycle(prevRespCycle);
        prevRespEvent->addChild(dr, eventRecorder)->addChild(tr.startEvent, eventRecorder);
        //tr.endEvent not linked to anything, it's a PUT
    }

    if (zinfo->numDomains > 1) {
        origPrevResp->produceCrossings(&eventRecorder);
        eventRecorder.getCrossingStack().clear();
    }
}


uint64_t CoreRecorder::cSimStart(uint64_t curCycle) {
    if (state == HALTED) return curCycle; //nothing to do

    DEBUG_MSG("[%s] Cycle %ld cSimStart %d", name.c_str(), curCycle, state);

    if (ownClock) {   // (1.12.288): core_recorder.h
        const uint64_t nextOwn = pimidHostToDev(zinfo->globPhaseCycles + zinfo->phaseLength);
        if (state == DRAINING && curCycle < nextOwn) curCycle = nextOwn;
        return curCycle;
    }

    uint64_t nextPhaseCycle = zinfo->globPhaseCycles + zinfo->phaseLength;

    // If needed, bring us to the current cycle
    if (state == RUNNING) {
        assert(curCycle >= nextPhaseCycle);

        // Cover delay to curCycle
        if (prevRespCycle < curCycle) {
            uint64_t delay = curCycle - prevRespCycle;
            TimingCoreEvent* ev = new (eventRecorder) TimingCoreEvent(delay, prevRespCycle-gapCycles, this);
            ev->setMinStartCycle(prevRespCycle);
            prevRespEvent->addChild(ev, eventRecorder);
            prevRespEvent = ev;
            prevRespCycle = curCycle;
        }

        // Add an event that STARTS in the next phase, so it never gets simulated on the current phase
        TimingCoreEvent* ev = new (eventRecorder) TimingCoreEvent(0, prevRespCycle-gapCycles, this);
        ev->setMinStartCycle(prevRespCycle);
        prevRespEvent->addChild(ev, eventRecorder);
        prevRespEvent = ev;
    } else if (state == DRAINING) { // add no event --- that's how we detect we're done draining
         if (curCycle < nextPhaseCycle) curCycle = nextPhaseCycle; // bring cycle up
    }
    return curCycle;
}

uint64_t CoreRecorder::cSimEnd(uint64_t curCycle) {
    if (state == HALTED) return curCycle; //nothing to do

    DEBUG_MSG("[%s] Cycle %ld done state %d", name.c_str(), curCycle, state);

    if (ownClock) {   // (1.12.288): core_recorder.h: no contention, no skew; the taper's cycle reached means drained
        if (state == DRAINING && ownLeaveCycle < pimidHostToDev(zinfo->globPhaseCycles + zinfo->phaseLength)) {
            lastUnhaltedCycle = ownLeaveCycle;
            state = HALTED;
        }
        return curCycle;
    }

    // Adjust curCycle to account for contention simulation delay

    // In our current clock, when did the last event start (1) before contention simulation, and (2) after contention simulation
    uint64_t lastEvCycle1 = lastEventSimulatedOrigStartCycle + gapCycles; //we add gapCycles because origStartCycle is in zll clocks
    uint64_t lastEvCycle2 = lastEventSimulatedStartCycle;

    assert(lastEvCycle1 <= curCycle);
    assert_msg(lastEvCycle2 <= curCycle, "[%s] lec2 %ld cc %ld, state %d", name.c_str(), lastEvCycle2, curCycle, state);
    if (unlikely(lastEvCycle1 > lastEvCycle2)) panic("[%s] Contention simulation introduced a negative skew, curCycle %ld, lc1 %ld lc2 %ld", name.c_str(), curCycle, lastEvCycle1, lastEvCycle2);

    uint64_t skew = lastEvCycle2 - lastEvCycle1;

    // Skew clock
    // Note that by adding to gapCycles, we keep the zll clock (defined as curCycle - gapCycles) constant.
    // We use the zll clock to translate origStartCycle correctly, even if it's coming from several phases back.
    if (joinqDbg() && skew) fprintf(stderr, "[JOINQ %s] cSimEnd SKEW=%lu curCycle %lu->%lu prevRespCycle %lu->%lu (memRespCycle NOT adjusted here)\n",
        name.c_str(), (unsigned long)skew, (unsigned long)curCycle, (unsigned long)(curCycle+skew), (unsigned long)prevRespCycle, (unsigned long)(prevRespCycle+skew));
    curCycle += skew;
    gapCycles += skew;
    prevRespCycle += skew;
    eventRecorder.setGapCycles(gapCycles);

    //NOTE: Suppose that we had a really long event, so long that in the next phase, lastEventSimulated is still the same. In this case, skew will be 0, so we do not need to remove it.

    /*DEBUG_MSG*/ //info("[%s] curCycle %ld zllCurCycle %ld lec1 %ld lec2 %ld skew %ld", name.c_str(), curCycle, curCycle-gapCycles, lastEvCycle1, lastEvCycle2, skew);

    if (!prevRespEvent) {
        //if we were RUNNING, the phase would have been tapered off
        assert_msg(state == DRAINING, "[%s] state %d lastEventSimulated startCycle %ld curCycle %ld", name.c_str(), state, lastEventSimulatedStartCycle, curCycle);
        lastUnhaltedCycle = lastEventSimulatedStartCycle; //the taper is a 0-delay event
        state = HALTED;
        DEBUG_MSG("[%s] lastEventSimulated reached (startCycle %ld), DRAINING -> HALTED", name.c_str(), lastEventSimulatedStartCycle);
    }
    return curCycle;
}

void CoreRecorder::reportEventSimulated(TimingCoreEvent* ev) {
    lastEventSimulatedStartCycle = ev->startCycle;
    lastEventSimulatedOrigStartCycle = ev->origStartCycle;
    if (unlikely(ev == prevRespEvent)) {
        // This is the last event in the sequence
        assert(state == DRAINING);
        prevRespEvent = nullptr;
    }
    eventRecorder.setStartSlack(ev->startCycle - ev->origStartCycle);
}

//Stats
uint64_t CoreRecorder::getUnhaltedCycles(uint64_t curCycle) const {
    uint64_t cycle = MAX(curCycle, ownClock ? pimidHostToDev(zinfo->globPhaseCycles) : zinfo->globPhaseCycles);   // (1.12.288)
    uint64_t haltedCycles =  totalHaltedCycles + ((state == HALTED)? (cycle - lastUnhaltedCycle) : 0);
    return cycle - haltedCycles;
}

uint64_t CoreRecorder::getElapsedCycles(uint64_t curCycle) const {
    return MAX(curCycle, ownClock ? pimidHostToDev(zinfo->globPhaseCycles) : zinfo->globPhaseCycles);
}

uint64_t CoreRecorder::getContentionCycles() const {
    return totalGapCycles + gapCycles;
}



