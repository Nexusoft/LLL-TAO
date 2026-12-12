/*__________________________________________________________________________________________

            Hash(BEGIN(Satoshi[2010]), END(Sunny[2012])) == Videlicet[2014]++

            (c) Copyright The Nexus Developers 2014 - 2026

            Distributed under the MIT software license, see the accompanying
            file COPYING or http://www.opensource.org/licenses/mit-license.php.

            "ad vocem populi" - To the Voice of the People

____________________________________________________________________________________________*/

#include <LLP/templates/connection.h>
#include <LLP/include/opcode_utility.h>
#include <LLP/templates/events.h>
#include <Util/include/debug.h>

namespace LLP
{

    /* Default Constructor */
    Connection::Connection()
    : BaseConnection<Packet>()
    {
    }


    /* Constructor */
    Connection::Connection(const Socket &SOCKET_IN, DDOS_Filter* DDOS_IN, bool fDDOSIn, bool fOutgoing)
    : BaseConnection<Packet>(SOCKET_IN, DDOS_IN, fDDOSIn, fOutgoing)
    {
    }


    /* Constructor */
    Connection::Connection(DDOS_Filter* DDOS_IN, bool fDDOSIn, bool fOutgoing)
   : BaseConnection<Packet>(DDOS_IN, fDDOSIn, fOutgoing)
   {
   }


    /* Default destructor */
    Connection::~Connection()
    {
    }


    /*  Regular Connection Read Packet Method. 
     *  Handles legacy 8-bit LLP framing: HEADER (1) + LENGTH (4) + DATA (LENGTH)
     */
    void Connection::ReadPacket()
    {
        int32_t nAvailable = Available();

        /* Handle Reading Packet Type Header (8-bit). */
        if(INCOMING.IsNull())
        {
            if(!ReadFrameField(vFrameHeader, 1, nAvailable))
                return;
            INCOMING.HEADER = vFrameHeader[0];
            vFrameHeader.clear();
        }

        /* Read the packet length. */
        if(!INCOMING.IsNull() && !INCOMING.fLengthRead)
        {
            if(ReadFrameField(vFrameLength, 4, nAvailable))
            {
                INCOMING.SetLength(vFrameLength);
                Event(EVENTS::HEADER);
                if(fd == INVALID_SOCKET)
                    return;

                if(OpcodeUtility::LooksLikeStatelessFrameOnLegacy(
                    INCOMING.HEADER, vFrameLength[0], INCOMING.LENGTH))
                {
                    const uint16_t nLikelyOpcode =
                        OpcodeUtility::Stateless::Mirror(vFrameLength[0]);
                    debug::error(FUNCTION, "Likely stateless 16-bit frame on legacy 8323 lane from ",
                        GetAddress().ToStringIP(), ": first bytes look like opcode 0x",
                        std::hex, nLikelyOpcode, std::dec,
                        " but legacy parsed length=", INCOMING.LENGTH,
                        ". Disconnecting wrong-lane transport.");
                    Disconnect();
                    return;
                }

                /* Validate immediately after the 4-byte length field is read.
                 * This matches the stateless reader's allocation hardening and
                 * prevents malformed header-only packets (for example PING
                 * with LENGTH > 0) from stalling forever as partial packets. */
                std::string strError;
                if(!OpcodeUtility::ValidatePacketLength(INCOMING, &strError))
                {
                    debug::error(FUNCTION, "Legacy packet length validation failed from ",
                        GetAddress().ToStringIP(), ": ", strError);
                    Disconnect();
                    return;
                }

                /* Pre-allocate the DATA vector to the declared packet length.
                 * Without reserve(), each subsequent insert() into a growing
                 * vector triggers a geometric reallocation (copy of all existing
                 * bytes).  With reserve(), the vector has capacity for the full
                 * payload up front, making every subsequent end-insert O(1).
                 * The declared length has already been validated above. */
                if(INCOMING.LENGTH > 0)
                    INCOMING.DATA.reserve(INCOMING.LENGTH);
                vFrameLength.clear();
            }
        }

        /* Handle Reading Packet Data. */
        if(HasBufferedTransport())
            nAvailable = std::max<int32_t>(nAvailable, 1);
        if(INCOMING.Header() && nAvailable > 0 && !INCOMING.IsNull() && INCOMING.DATA.size() < INCOMING.LENGTH)
        {
            /* The maximum number of bytes to read is the number of bytes specified in the message length,
               minus any already read on previous reads*/
            uint32_t nMaxRead = (uint32_t)(INCOMING.LENGTH - INCOMING.DATA.size());

            /* Vector to receive the read bytes. This should be the smaller of the number of bytes currently available or the
               maximum amount to read */
            std::vector<uint8_t> DATA(std::min((uint32_t)nAvailable, nMaxRead), 0);

            /* Read up to the buffer size. */
            int32_t nRead = Read(DATA, DATA.size());

            /* If something was read, insert it into the packet data.  NOTE: that due to SSL packet framing we could end up
               reading less bytes than appear available.  Therefore we only copy the number of bytes actually read */
            if(nRead > 0)
                INCOMING.DATA.insert(INCOMING.DATA.end(), DATA.begin(), DATA.begin() + nRead);

            /* If the packet is now considered complete, fire the packet complete event */
            if(INCOMING.Complete())
                Event(EVENTS::PACKET, static_cast<uint32_t>(nRead > 0 ? nRead : 0));
        }
    }

}
