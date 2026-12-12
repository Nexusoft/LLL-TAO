/*__________________________________________________________________________________________

            Hash(BEGIN(Satoshi[2010]), END(Sunny[2012])) == Videlicet[2014]++

            (c) Copyright The Nexus Developers 2014 - 2026

            Distributed under the MIT software license, see the accompanying
            file COPYING or http://www.opensource.org/licenses/mit-license.php.

            "ad vocem populi" - To the Voice of the People

____________________________________________________________________________________________*/

#include <LLP/templates/base_connection.h>
#include <LLP/templates/ddos.h>
#include <LLP/templates/events.h>

#include <LLP/packets/packet.h>
#include <LLP/packets/stateless_packet.h>
#include <LLP/packets/http.h>
#include <LLP/packets/message.h>

#include <LLP/templates/trigger.h>

#include <Util/include/debug.h>
#include <Util/include/hex.h>
#include <Util/include/args.h>

#include <Util/include/runtime.h>


namespace LLP
{

    /* Total incoming packets. */
    template <class PacketType>
    std::atomic<uint64_t> BaseConnection<PacketType>::REQUESTS;


    /* Total outgoing packets. */
    template <class PacketType>
    std::atomic<uint64_t> BaseConnection<PacketType>::PACKETS;


    /* Total connection requests. */
    template <class PacketType>
    std::atomic<uint64_t> BaseConnection<PacketType>::CONNECTIONS;


    /* Total connection requests. */
    template <class PacketType>
    std::atomic<uint64_t> BaseConnection<PacketType>::DISCONNECTS;


    /* Build Base Connection with no parameters */
    template <class PacketType>
    BaseConnection<PacketType>::BaseConnection()
    : Socket          ( )
    , INCOMING        ( )
    , DDOS            (nullptr)
    , nLatency        (std::numeric_limits<uint32_t>::max())
    , fDDOS           (false)
    , fOUTGOING       (false)
    , fCONNECTED      (false)
    , nConsecutivePollEmptyStrikes(0)
    , nDataThread     (-1)
    , nDataIndex      (-1)
    , FLUSH_CONDITION (nullptr)
    , FLUSH_CONDITION_MUTEX(nullptr)
    , fEVENT          (false)
    , EVENT_MUTEX     ( )
    , EVENT_CONDITION ( )
    , TRIGGER_MUTEX   ( )
    , TRIGGERS        ( )
    {
        INCOMING.SetNull();
    }

    /* Build Base Connection with all Parameters. */
    template <class PacketType>
    BaseConnection<PacketType>::BaseConnection(const Socket &SOCKET_IN, DDOS_Filter* DDOS_IN, bool fDDOSIn, bool fOutgoing)
    : Socket          (SOCKET_IN)
    , INCOMING        ( )
    , DDOS            (DDOS_IN)
    , nLatency        (std::numeric_limits<uint32_t>::max())
    , fDDOS           (fDDOSIn)
    , fOUTGOING       (fOutgoing)
    , fCONNECTED      (false)
    , nConsecutivePollEmptyStrikes(0)
    , nDataThread     (-1)
    , nDataIndex      (-1)
    , FLUSH_CONDITION (nullptr)
    , FLUSH_CONDITION_MUTEX(nullptr)
    , fEVENT          (false)
    , EVENT_MUTEX     ( )
    , EVENT_CONDITION ( )
    , TRIGGER_MUTEX   ( )
    , TRIGGERS        ( )
    {
    }


    /* Build Base Connection with all Parameters. */
    template <class PacketType>
    BaseConnection<PacketType>::BaseConnection(DDOS_Filter* DDOS_IN, bool fDDOSIn, bool fOutgoing)
    : Socket          ( )
    , INCOMING        ( )
    , DDOS            (DDOS_IN)
    , nLatency        (std::numeric_limits<uint32_t>::max())
    , fDDOS           (fDDOSIn)
    , fOUTGOING       (fOutgoing)
    , fCONNECTED      (false)
    , nConsecutivePollEmptyStrikes(0)
    , nDataThread     (-1)
    , nDataIndex      (-1)
    , FLUSH_CONDITION (nullptr)
    , FLUSH_CONDITION_MUTEX(nullptr)
    , fEVENT          (false)
    , EVENT_MUTEX     ( )
    , EVENT_CONDITION ( )
    , TRIGGER_MUTEX   ( )
    , TRIGGERS        ( )
    {
    }


    /* Default destructor */
    template <class PacketType>
    BaseConnection<PacketType>::~BaseConnection()
    {
        {
            LOCK(TRIGGER_MUTEX);

            /* Release all of our triggers before disconnect. */
            for(auto& rTrigger : TRIGGERS)
            {
                /* Check that the trigger was active. */
                if(rTrigger.second)
                    rTrigger.second->notify_all();
            }
        }

        /* Standard shutdown sequence. */
        Disconnect();
        SetNull();
    }


    /* Adds a new event listener to this connection to fire off condition variables on specific message types.*/
    template <class PacketType>
    void BaseConnection<PacketType>::AddTrigger(const message_t nMsg, Trigger* TRIGGER)
    {
        LOCK(TRIGGER_MUTEX);

        TRIGGERS[nMsg] = TRIGGER;
    }


    /* Release an event listener from tirggers. */
    template <class PacketType>
    void BaseConnection<PacketType>::Release(const message_t nMsg)
    {
        LOCK(TRIGGER_MUTEX);

        TRIGGERS.erase(nMsg);
    }


    /* Release an event listener from tirggers. */
    template <class PacketType>
    void BaseConnection<PacketType>::NotifyTriggers()
    {
        LOCK(TRIGGER_MUTEX);

        /* Release all of our triggers before disconnect. */
        for(auto& rTrigger : TRIGGERS)
        {
            /* Check that the trigger was active. */
            if(rTrigger.second)
                rTrigger.second->notify_all();
        }
    }


    /*  Sets the object to an invalid state. */
    template <class PacketType>
    void BaseConnection<PacketType>::SetNull()
    {
        fd              = -1;
        nError          = 0;
        DDOS            = nullptr;
        FLUSH_CONDITION = nullptr;
        FLUSH_CONDITION_MUTEX = nullptr;
        fDDOS           = false;
        fOUTGOING       = false;
        fCONNECTED      = false;
        nConsecutivePollEmptyStrikes = 0;
        nDataThread     = -1;
        nDataIndex      = -1;

        INCOMING.SetNull();
    }


    /*  Connection flag to determine if socket should be handled if not connected. */
    template <class PacketType>
    bool BaseConnection<PacketType>::Connected() const
    {
        return fCONNECTED.load();
    }

    /* Flag to detect if connection is an inbound connection. */
    template <class PacketType>
    bool BaseConnection<PacketType>::Incoming() const
    {
        return !fOUTGOING.load();
    }


    /*  Handles two types of packets, requests which are of header >= 128,
     *  and data which are of header < 128. */
    template <class PacketType>
    bool BaseConnection<PacketType>::PacketComplete() const
    {
        return INCOMING.Complete();
    }


    /*  Used to reset the packet to Null after it has been processed.
     *  This then flags the Connection to read another packet. */
    template <class PacketType>
    void BaseConnection<PacketType>::ResetPacket()
    {
        INCOMING.SetNull();
        vFrameHeader.clear();
        vFrameLength.clear();
    }


    /*  Write a single packet to the TCP stream. */
    template <class PacketType>
    bool BaseConnection<PacketType>::WritePacket(const PacketType& PACKET)
    {
        return WritePacket(PACKET, false);
    }


    template <class PacketType>
    bool BaseConnection<PacketType>::WritePacket(const PacketType& PACKET, bool fPriority)
    {
        return WritePacket(PACKET, fPriority, {});
    }


    template <class PacketType>
    bool BaseConnection<PacketType>::WritePacket(const PacketType& PACKET, bool fPriority,
                                                  const std::function<bool()>& fnMaySend,
                                                  const std::function<void()>& fnSent)
    {
        LOCK(DELIVERY_MUTEX);
        if(!WritePacket(PACKET, fPriority, fnMaySend))
            return false;

        /* Publish before the next guarded write, but outside the flush/socket locks. */
        if(fnSent)
            fnSent();
        return true;
    }


    template <class PacketType>
    bool BaseConnection<PacketType>::WritePacket(const PacketType& PACKET, bool fPriority,
                                                  const std::function<bool()>& fnMaySend)
    {
        return WritePacketBytes(PACKET.GetBytes(), fPriority, fnMaySend, 1);
    }


    template <class PacketType>
    bool BaseConnection<PacketType>::WritePacketPair(const PacketType& first, const PacketType& second)
    {
        auto bytes = first.GetBytes();
        const auto next = second.GetBytes();
        bytes.insert(bytes.end(), next.begin(), next.end());
        return WritePacketBytes(bytes, false, {}, 2);
    }


    template <class PacketType>
    bool BaseConnection<PacketType>::WritePacketBytes(const std::vector<uint8_t>& vBytes, bool fPriority,
                                                      const std::function<bool()>& fnMaySend, uint32_t nPackets)
    {
        /* Pair buffered-state changes and notification with the flush wait. */
        std::unique_lock<std::mutex> FLUSH_LOCK;
        if(FLUSH_CONDITION_MUTEX)
            FLUSH_LOCK = std::unique_lock<std::mutex>(*FLUSH_CONDITION_MUTEX);

        bool fQueued = false;

        /* Per-connection buffer limit — mining connections return a larger value
         * (5 MB by default) so push notifications are not dropped under normal
         * mining pressure.
         * Virtual dispatch; no mutex, minimal overhead on the hot path. */
        const uint64_t nMaxSendBuffer = GetMaxSendBuffer();

        const uint64_t nWireSize = WriteWireSize(vBytes.size());
        const uint64_t nBufferedAfterWrite = Buffered() + nWireSize;

        /* Reserve space for critical control messages (keepalive ACK, session
         * status, round state).  Proportional to buffer size: 1% of max,
         * minimum 1 KB.  For 3 MB P2P: ~30 KB.  For 5 MB mining: ~50 KB.
         * The old hardcoded 1 KB was meaningless for large mining buffers. */
        const uint64_t nReserve = std::max(uint64_t(1024), nMaxSendBuffer / 100);

        /* Stop sending packets if send buffer is full. */
        if(nBufferedAfterWrite + nReserve < nMaxSendBuffer
        || (fBufferFull.load() && nBufferedAfterWrite < nMaxSendBuffer)) //catch for critical messages (< reserve)
        {
            if(fnMaySend && !fnMaySend())
                return false;

            /* Debug dump of message type. */
            debug::log(4, NODE, "sent packet (", vBytes.size(), " bytes)");

            /* Debug dump of packet data. */
            if(config::nVerbose >= 5)
                PrintHex(vBytes);

            /* A fatal socket error means no payload was queued. Partial writes
             * and temporary backpressure are buffered by Socket::Write. */
            if(Write(vBytes, vBytes.size(), fPriority) < 0)
                debug::log(1, NODE, "packet could not be sent or buffered");
            else
            {
                PACKETS.fetch_add(nPackets);
                fQueued = true;
            }
        }
        else
        {
            /* For authenticated mining connections, packet drops are critical — push
             * notifications are the primary mechanism for delivering fresh work.
             * Log at level 0 so operators can see buffer pressure issues.
             * For P2P connections, keep the existing level 4 to avoid log spam. */
            if(IsTimeoutExempt())
            {
                debug::log(0, NODE, "WARNING: Socket buffer full — packet DROPPED for authenticated miner."
                    " Packet wire size: ", nWireSize, " bytes.  Buffered: ", Buffered(),
                    " bytes.  MaxSendBuffer: ", nMaxSendBuffer, " bytes");
            }
            else
            {
                debug::log(4, NODE, "Socket buffer full. Packet wire size: ", nWireSize, " bytes.  Buffered: ", Buffered(), " bytes");
            }

            /* set buffer to full */
            fBufferFull.store(true);
        }

        /* Notify condition if available. */
        if(FLUSH_CONDITION && Buffered())
            FLUSH_CONDITION->notify_all();

        return fQueued;
    }


    /*  Connect Socket to a Remote Endpoint. */
    template <class PacketType>
    bool BaseConnection<PacketType>::Connect(const BaseAddress &addrConnect)
    {
        std::string strConnect = addrConnect.ToStringIP();

        /* Check for connect to self */
        if(addr.ToStringIP() == strConnect)
            return debug::error(NODE, "cannot self-connect");

        /* Debug information. */
        debug::log(3, NODE, "Connecting to ", strConnect);

        // Connect
        if(Attempt(addrConnect))
        {
            debug::log(3, NODE, "Connected to ", strConnect);

            fCONNECTED  = true;
            fOUTGOING   = true;

            return true;
        }

        return false;
    }


    /* Disconnect Socket. Cleans up memory usage to prevent "memory runs" from poor memory management. */
    template <class PacketType>
    void BaseConnection<PacketType>::Disconnect()
    {
        /* Wake any potential sleeping connections up on disconnect. */
        NotifyEvent();

        if(fCONNECTED.load())
        {
            Close();
            fCONNECTED = false;
        }
    }


    /* Notify connection an event occured to wake up a sleeping connection. */
    template <class PacketType>
    void BaseConnection<PacketType>::NotifyEvent()
    {
        /* Set the events flag and notify. */
        fEVENT = true;
        EVENT_CONDITION.notify_all();
    }


    /* Have connection wait for a notify signal to wake up. */
    template <class PacketType>
    void BaseConnection<PacketType>::WaitEvent()
    {
        /* Reset the events flag. */
        fEVENT = false;

        /* Wait for a notify signal. */
        std::unique_lock<std::mutex> lk(EVENT_MUTEX);
        EVENT_CONDITION.wait(lk, [this]{return fEVENT.load() || config::fShutdown.load(); });
    }


    /* Explicity instantiate all template instances needed for compiler. */
    template class BaseConnection<Packet>;
    template class BaseConnection<MessagePacket>;
    template class BaseConnection<HTTPPacket>;
    template class BaseConnection<StatelessPacket>;

}
