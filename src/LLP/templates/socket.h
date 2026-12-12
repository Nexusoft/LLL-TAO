/*__________________________________________________________________________________________

            Hash(BEGIN(Satoshi[2010]), END(Sunny[2012])) == Videlicet[2014]++

            (c) Copyright The Nexus Developers 2014 - 2026

            Distributed under the MIT software license, see the accompanying
            file COPYING or http://www.opensource.org/licenses/mit-license.php.

            "ad vocem populi" - To the Voice of the People

____________________________________________________________________________________________*/

#pragma once
#ifndef NEXUS_LLP_TEMPLATES_SOCKET_H
#define NEXUS_LLP_TEMPLATES_SOCKET_H


#include <LLP/include/base_address.h>

#include <vector>
#include <cstdint>
#include <mutex>
#include <atomic>
#include <memory>


typedef struct ssl_st SSL;
typedef struct ssl_ctx_st SSL_CTX;

namespace LLP
{
    class MiningNoiseSocket;

    /** Max send buffer size. **/
    const uint64_t MAX_SEND_BUFFER = 17 * 1024 * 1024; //17MB max send buffer


    /** Socket
     *
     *  Base Template class to handle outgoing / incoming LLP data for both
     *  Client and Server.
     *
     **/
    class Socket : public pollfd
    {
        friend class PeerTLS;

        /** Mutex for thread synchronization. **/
        mutable std::recursive_mutex SOCKET_MUTEX;


        /* SSL object */
        SSL* pSSL;
        std::shared_ptr<MiningNoiseSocket> miningNoise;

        int32_t ReadNoise(void* data, size_t size);
        int32_t WriteWire(const std::vector<uint8_t>& data, size_t size);

    protected:

        /** Size charged to the send buffer (including Noise record overhead). **/
        uint64_t WriteWireSize(size_t nBytes) const;

        /** Mutex to protect buffered data. **/
        mutable std::mutex ADDRESS_MUTEX;


        /** Keep track of last time data was sent. **/
        std::atomic<uint64_t> nLastSend;


        /** Keep track of last time data was received. **/
        std::atomic<uint64_t> nLastRecv;

        /** Total plaintext bytes read, used to detect TLS receive progress. **/
        std::atomic<uint64_t> nReceivedBytes{0};
        std::atomic<bool> fTLSReadWantsWrite{false};
        std::vector<uint8_t> vTLSReadBuffer;
        size_t nTLSReadOffset{0};
        size_t nTLSReadSize{0};


        /** The error codes for socket. **/
        std::atomic<int32_t> nError;


        /** Ordered overflow buffer for complete and partially sent packets. **/
        std::vector<uint8_t> vBuffer;


        /** Read offset into vBuffer.
         *
         *  Instead of erasing sent bytes from the front of vBuffer (O(n) memmove),
         *  Flush() advances this offset past the bytes it has sent.  vBuffer is
         *  compacted (cleared and offset reset) only when all bytes have been
         *  consumed, keeping every Flush() iteration O(1) for the common case.
         *
         *  Protected by SOCKET_MUTEX (same as vBuffer).
         *  Always satisfies: m_nFlushOffset <= vBuffer.size(). **/
        size_t m_nFlushOffset;

        /* An SSL_write that returns WANT_* must be retried with the same length. */
        size_t m_nTLSRetrySize;

        /** Keep track of total buffered bytes. */
        std::atomic<uint64_t> nBufferSize;


        /** Flag to catch if buffer write failed. **/
        std::atomic<bool> fBufferFull;


    public:


        /** Flag to detect consecutive errors. **/
        std::atomic<uint32_t> nConsecutiveErrors;


        /** Timeout flags. **/
        enum
        {
            READ  = (1 << 1),
            WRITE = (1 << 2),
            ALL   = (READ | WRITE)
        };


        /** The address of this connection. */
        BaseAddress addr;


        /** The default constructor. **/
        Socket();


        /** Copy constructor. **/
        Socket(const Socket& socket);


        /** The socket constructor. **/
        Socket(int32_t nSocketIn, const BaseAddress &addrIn, const bool& fSSL = false,
               SSL_CTX* pContext = nullptr);


        /** Constructor for socket
         *
         *  @param[in] addrConnect The address to connect socket to
         *
         **/
        Socket(const BaseAddress &addrConnect, const bool& fSSL = false);


        /** Destructor for socket **/
        virtual ~Socket();


        /** GetAddress
         *
         *  Returns the address of the socket.
         *
         **/
        BaseAddress GetAddress() const;


        /** Reset
        *
        *  Resets the internal timers.
        *
        **/
        void Reset();


        /** Attempts
         *
         *  Attempts to connect the socket to an external address
         *
         *  @param[in] addrConnect The address to connect to
         *
         *  @return true if the socket is in a valid state.
         *
         **/
        bool Attempt(const BaseAddress &addrDest, uint32_t nTimeout = 3000);


        /** Available
         *
         *  Poll the socket to check for available data
         *
         *  @return the total bytes available for read
         *
         **/
        int32_t Available() const;

        /** A secure transport may retain readable bytes after the fd drains. **/
        bool ReadBuffered() const;
        bool HasBufferedTransport() const;

        bool EnableMiningNoise(bool stateless);
        enum class NoiseReadiness { Ready, Waiting, ReplySent, Failed };
        NoiseReadiness AdvanceMiningNoise();
        enum class NoiseHealth { Healthy, TimedOut, Failed };
        NoiseHealth MiningNoiseHealth() const;
        bool HasPartialMiningNoiseRecord() const;

        uint64_t ReceivedBytes() const { return nReceivedBytes.load(); }
        bool TLSReadWantsWrite() const { return fTLSReadWantsWrite.load(); }


        /** Close
         *
         *  Clear resources associated with socket and return to invalid state.
         *
         **/
        void Close();


        /** Read
         *
         *  Read data from the socket buffer non-blocking
         *
         *  @param[out] vData The byte vector to read into
         *  @param[in] nBytes The total bytes to read
         *
         *  @return the total bytes that were read
         *
         **/
        int32_t Read(std::vector<uint8_t>& vData, size_t nBytes);


        /** Read
         *
         *  Read data from the socket buffer non-blocking
         *
         *  @param[out] vchData The char vector to read into
         *  @param[in] nBytes The total bytes to read
         *
         *  @return the total bytes that were read
         *
         **/
        int32_t Read(std::vector<int8_t>& vchData, size_t nBytes);


        /** Write
         *
         *  Write data into the socket buffer non-blocking
         *
         *  @param[in] vData The byte vector of data to be written
         *  @param[in] nBytes The total bytes to write
         *
         *  @return the total bytes that were written
         *
         **/
        int32_t Write(const std::vector<uint8_t>& vData, size_t nBytes);

        /* Priority is retained for callers, but cannot reorder the byte stream. */
        int32_t Write(const std::vector<uint8_t>& vData, size_t nBytes, bool fPriority);

        /** Send-buffer limit shared by packet admission, Noise writes, and connection health checks. **/
        virtual uint64_t GetMaxSendBuffer() const;


        /** Flush
         *
         *  Flushes data out of the overflow buffer
         *
         *  @return the total bytes that were written
         *
         **/
        int32_t Flush();


        /** Timeout
        *
        *  Determines if nTime seconds have elapsed since last Read / Write.
        *
        *  @param[in] nTime The time in seconds.
        *  @param[in] nFlags Flags to determine if checking reading or writing timeouts.
        *
        **/
        bool Timeout(const uint32_t nTime, const uint8_t nFlags = ALL) const;


        /** Buffered
         *
         *  Get the amount of data buffered.
         *
         **/
        uint64_t Buffered() const;


        /** IsNull
         *
         *  Checks if is in null state.
         *
         **/
        bool IsNull() const;


        /** Errors
          *
          *  Checks for any flags in the Error Handle.
          *
          **/
        bool Errors() const;


        /** RefreshSocketError
         *
         *  Query the kernel's pending SO_ERROR state for this socket and cache
         *  any non-zero result into nError so the DataThread can remove the
         *  connection on its next pass.
         *
         *  @return the pending socket error code, or 0 if none is pending.
         *
         **/
        int32_t RefreshSocketError();


        /** Error
         *
         *  Give the message (c-string) of the error in the socket.
         *
         **/
        const char* Error() const;


        /** SetSSL
         *
         *  Creates or destroys the SSL object depending on the flag set.
         *
         *  @param[in] fSSL_ The flag to set SSL on or off.
         *
         **/
         void SetSSL(bool fSSL, SSL_CTX* pContext = nullptr);


         /** IsSSL
          *
          * Determines if socket is using SSL encryption.
          *
          **/
          bool IsSSL() const;


    private:

        int32_t ReadTLS(void* pData, size_t nBytes);

        /** error_code
         *
         *  Returns the error of socket if any
         *
         *  @return error code of the socket
         *
         **/
        int32_t error_code() const;

    };

}

#endif
