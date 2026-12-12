/*__________________________________________________________________________________________

            Hash(BEGIN(Satoshi[2010]), END(Sunny[2012])) == Videlicet[2014]++

            (c) Copyright The Nexus Developers 2014 - 2026

            Distributed under the MIT software license, see the accompanying
            file COPYING or http://www.opensource.org/licenses/mit-license.php.

            "ad vocem populi" - To the Voice of the People

____________________________________________________________________________________________*/

#include <string>
#include <vector>
#include <algorithm>
#include <cerrno>
#include <chrono>
#include <cstring>
#include <limits>
#include <stdio.h>

#include <LLP/include/network.h>
#include <LLP/include/mining_noise_socket.h>
#include <LLP/include/tcp_keepalive.h>
#include <LLP/templates/socket.h>

#include <Util/include/runtime.h>
#include <Util/include/debug.h>

#ifndef WIN32
#include <arpa/inet.h>
#include <sys/ioctl.h>
#endif

#include <openssl/ssl.h>
#include <openssl/err.h>
#include <openssl/opensslv.h>

namespace LLP
{
    namespace
    {
        constexpr auto TLS_HANDSHAKE_TIMEOUT = std::chrono::seconds(5);

        int TLSHandshakePollTimeout(const std::chrono::steady_clock::time_point& deadline)
        {
            const auto remaining = deadline - std::chrono::steady_clock::now();
            if(remaining <= std::chrono::steady_clock::duration::zero())
                return 0;
            return static_cast<int>(std::min(std::chrono::ceil<std::chrono::milliseconds>(remaining),
                                             std::chrono::milliseconds(100)).count());
        }

        std::string SocketErrorMessage(const int32_t nCode)
        {
        #ifdef WIN32
            char szMessage[1024] = {};
            const DWORD nLength = FormatMessageA(FORMAT_MESSAGE_FROM_SYSTEM | FORMAT_MESSAGE_IGNORE_INSERTS,
                nullptr, static_cast<DWORD>(nCode), 0, szMessage, sizeof(szMessage), nullptr);
            if(nLength == 0)
                return "unknown Winsock error";
            std::string strMessage(szMessage, nLength);
            while(!strMessage.empty() && (strMessage.back() == '\r' || strMessage.back() == '\n'))
                strMessage.pop_back();
            return strMessage;
        #else
            return strerror(nCode);
        #endif
        }

        void ClearTLSErrorState()
        {
            ERR_clear_error();
        #ifdef WIN32
            WSASetLastError(0);
        #else
            errno = 0;
        #endif
        }

        void LogTLSFailure(const char* operation, const BaseAddress& address,
                           const int32_t nSSLError, const int32_t nSocketError)
        {
            std::string strDetail;
            if(nSSLError == SSL_ERROR_SYSCALL)
            {
                strDetail = debug::safe_printstr(" (socket error ", nSocketError, ": ",
                    nSocketError ? SocketErrorMessage(nSocketError) : "none", ")");
            }

            unsigned long nOpenSSLError = 0;
            while((nOpenSSLError = ERR_get_error()) != 0)
            {
                char szError[256];
                ERR_error_string_n(nOpenSSLError, szError, sizeof(szError));
                strDetail += debug::safe_printstr(" [", szError, "]");
            }

            debug::log(3, operation, " failed ", address.ToString(),
                       " (SSL error ", nSSLError, ")", strDetail);
        }
    }

    /* The default constructor. */
    Socket::Socket()
    : pollfd             ( )
    , SOCKET_MUTEX       ( )
    , pSSL(nullptr)
    , ADDRESS_MUTEX      ( )
    , nLastSend          (0)
    , nLastRecv          (0)
    , nError             (0)
    , vBuffer            ( )
    , m_nFlushOffset     (0)
    , m_nTLSRetrySize    (0)
    , nBufferSize        (0)
    , fBufferFull        (false)
    , nConsecutiveErrors (0)
    , addr               ( )
    {
        fd = INVALID_SOCKET;
        events = POLLIN;

        /* Reset the internal timers. */
        Reset();
    }


    /* Copy constructor. */
    Socket::Socket(const Socket& socket)
    : pollfd             (socket)
    , SOCKET_MUTEX       ( )
    , pSSL(nullptr)
    , miningNoise        (socket.miningNoise)
    , ADDRESS_MUTEX      ( )
    , nLastSend          (socket.nLastSend.load())
    , nLastRecv          (socket.nLastRecv.load())
    , nReceivedBytes     (socket.nReceivedBytes.load())
    , fTLSReadWantsWrite (socket.fTLSReadWantsWrite.load())
    , vTLSReadBuffer     (socket.vTLSReadBuffer)
    , nTLSReadOffset     (socket.nTLSReadOffset)
    , nTLSReadSize       (socket.nTLSReadSize)
    , nError             (socket.nError.load())
    , vBuffer            (socket.vBuffer)
    , m_nFlushOffset     (socket.m_nFlushOffset)
    , m_nTLSRetrySize    (socket.m_nTLSRetrySize)
    , nBufferSize        (socket.nBufferSize.load())
    , fBufferFull        (socket.fBufferFull.load())
    , nConsecutiveErrors (socket.nConsecutiveErrors.load())
    , addr               (socket.addr)
    {
        if(socket.pSSL)
        {
            /* Assign the SSL struct and increment the reference count so that we don't destroy it twice */
            pSSL = socket.pSSL;

            /* In OpenSSL 1.0 the reference count is accessed directly.  We use CRYPTO_add to increment it so that it is threadsafe.
               From OpenSSL 1.1.0 onwards the SSL object has been made opaque so we need to incrememt it using SSL_up_ref */
            #if OPENSSL_VERSION_NUMBER < 0x10100000L
                CRYPTO_add(&pSSL->references, 1, CRYPTO_LOCK_SSL);
            #else
                SSL_up_ref(pSSL);
            #endif

            /* The shared SSL object already owns a BIO for this descriptor.
             * Replacing it here can discard data buffered during the handshake. */
        }

    }


    /** The socket constructor. **/
    Socket::Socket(int32_t nSocketIn, const BaseAddress &addrIn, const bool& fSSL, SSL_CTX* pContext)
    : pollfd             ( )
    , SOCKET_MUTEX       ( )
    , pSSL(nullptr)
    , ADDRESS_MUTEX      ( )
    , nLastSend          (0)
    , nLastRecv          (0)
    , nError             (0)
    , vBuffer            ( )
    , m_nFlushOffset     (0)
    , m_nTLSRetrySize    (0)
    , nBufferSize        (0)
    , fBufferFull        (false)
    , nConsecutiveErrors (0)
    , addr               (addrIn)
    {
        fd = nSocketIn;
        events = POLLIN;

        /* Determine if socket should use SSL. */
        SetSSL(fSSL, pContext);

        /* TCP connection is ready. Do server side SSL. */
        if(fSSL)
        {
            if(!pSSL)
            {
                nError.store(SOCKET_ERROR);
                return;
            }
#ifdef WIN32
            unsigned long nNonBlocking = 1;
            if(ioctlsocket(fd, FIONBIO, &nNonBlocking) != 0)
#else
            const int nFlags = fcntl(fd, F_GETFL, 0);
            if(nFlags < 0 || fcntl(fd, F_SETFL, nFlags | O_NONBLOCK) < 0)
#endif
            {
                nError.store(SOCKET_ERROR);
                SSL_free(pSSL);
                pSSL = nullptr;
                return;
            }
            /* Set our initial SSL context's. */
            SSL_set_fd(pSSL, fd);
            SSL_set_accept_state(pSSL);

            /* Make sure socket errors are in clean state. */
            nError.store(0);

            /* Setup poll objects. */
            pollfd fds[1];
            fds[0].events  = POLLIN;
            fds[0].revents = 0;
            fds[0].fd      = fd;

            /* Track our accept status. */
            int32_t nStatus = 0; //set to poll timeout

            const auto deadline = std::chrono::steady_clock::now() + TLS_HANDSHAKE_TIMEOUT;
            while(!config::fShutdown.load() && nStatus == 0
                  && std::chrono::steady_clock::now() < deadline)
            {
                /* Attempt to accept incoming SSL. */
                ClearTLSErrorState();
                const int32_t nAccept = SSL_accept(pSSL);
                const int32_t nSocketError = WSAGetLastError();

                /* Check for successful accept */
                if(nAccept == 1)
                {
                    nStatus = 1;
                    break;
                }

                /* Check our errors internally. */
                const int32_t nErrors =
                    SSL_get_error(pSSL, nAccept);

                /* Check our error messages now. */
                switch(nErrors)
                {
                    /* We will get this signal if the SSL_accept is waiting for data to read. */
                    case SSL_ERROR_WANT_READ:
                    {
                        fds[0].events = POLLIN;
                        break;
                    }

                    /* We will get this signal if the SSL_accept is waiting for data to write. */
                    case SSL_ERROR_WANT_WRITE:
                    {
                        fds[0].events = POLLOUT;
                        break;
                    }

                    /* All other errors terminate the handshake. */
                    default:
                    {
                        nError.store(nErrors);
                        nStatus = -1;
                        LogTLSFailure("SSL_accept", addrIn, nErrors, nSocketError);
                        break;
                    }
                }

                /* We want to poll the socket while we are waiting for non-blocking state or a timeout */
                if(nStatus == 0)
                {
                    const int nPollTimeout = TLSHandshakePollTimeout(deadline);
#ifdef WIN32
                    const int32_t nPoll = WSAPoll(&fds[0], 1, nPollTimeout);
#else
                    const int32_t nPoll = poll(&fds[0], 1, nPollTimeout);
#endif

                    /* Check poll for errors. */
                    if(nPoll < 0 || (fds[0].revents & (POLLERR | POLLHUP | POLLNVAL)))
                    {
                        debug::log(3, FUNCTION, "SSL Handshake: poll failed for ", addrIn.ToString());
                        nError.store(SOCKET_ERROR);
                        nStatus = -1;
                        break;
                    }
                }
            }

            /* Check for timeout. */
            if(nStatus == 0)
            {
                debug::log(3, FUNCTION, "SSL Handshake: poll timeout for ", addrIn.ToString());
                nError.store(SOCKET_ERROR);
            }

            /* Check for any poll errors now. */
            //if((fds[0].revents & POLLERR) || (fds[0].revents & POLLHUP))
            //{
            //    debug::log(3, FUNCTION, "SSL Handshake: poll errors for ", addrIn.ToString());
            //    nError.store(SOCKET_ERROR);
            //}

            /* Make sure our socket is in a clean state. */
            if(nStatus != 1) //this is our connected flag
            {
                /* Free the SSL resources */
                SSL_free(pSSL);
                pSSL = nullptr;
            }
            else
                debug::log(3, FUNCTION, "SSL Connection Accepted ", SSL_get_cipher(pSSL));
        }

        /* Reset the internal timers. */
        Reset();
    }


    /* Constructor for socket */
    Socket::Socket(const BaseAddress &addrConnect, const bool& fSSL)
    : pollfd             ( )
    , SOCKET_MUTEX       ( )
    , pSSL(nullptr)
    , ADDRESS_MUTEX      ( )
    , nLastSend          (0)
    , nLastRecv          (0)
    , nError             (0)
    , vBuffer            ( )
    , m_nFlushOffset     (0)
    , m_nTLSRetrySize    (0)
    , nBufferSize        (0)
    , fBufferFull        (false)
    , nConsecutiveErrors (0)
    , addr               ( )
    {
        fd = INVALID_SOCKET;
        events = POLLIN;

        /* Reset the internal timers. */
        Reset();

        /* Determine if socket should use SSL. */
        SetSSL(fSSL);

        /* Connect socket to external address. */
        Attempt(addrConnect);
    }


    /* Destructor for socket */
    Socket::~Socket()
    {
        /* Free the ssl object. */
        SetSSL(false);

        /* Close the socket to free the fd. */
        Close();
    }


    /* Returns the address of the socket. */
    BaseAddress Socket::GetAddress() const
    {
        LOCK(ADDRESS_MUTEX);

        return addr;
    }


    /* Resets the internal timers. */
    void Socket::Reset()
    {
        /* Atomic data types, no need for lock */
        nLastRecv = runtime::timestamp(true);
        nLastSend = runtime::timestamp(true);

        /* Reset errors. */
        nConsecutiveErrors = 0;
    }


    /* Connects the socket to an external address */
    bool Socket::Attempt(const BaseAddress &addrDest, uint32_t nTimeout)
    {
        runtime::timer nElapsed;
        nElapsed.Start();

        bool fConnected = false;

        /* Create the Socket Object (Streaming TCP/IP).
         * SOCK_CLOEXEC prevents the fd from leaking into child processes
         * spawned by std::system() (e.g. -blocknotify). */
        {
            LOCK(ADDRESS_MUTEX);

#ifdef SOCK_CLOEXEC
            if(addrDest.IsIPv4())
                fd = socket(AF_INET, SOCK_STREAM | SOCK_CLOEXEC, IPPROTO_TCP);
            else
                fd = socket(AF_INET6, SOCK_STREAM | SOCK_CLOEXEC, IPPROTO_TCP);
#else
            if(addrDest.IsIPv4())
                fd = socket(AF_INET, SOCK_STREAM, IPPROTO_TCP);
            else
                fd = socket(AF_INET6, SOCK_STREAM, IPPROTO_TCP);
#endif

            /* Catch failure if socket couldn't be initialized. */
            if (fd == INVALID_SOCKET)
                return false;
        }

#if !defined(SOCK_CLOEXEC) && !defined(WIN32)
        /* Fallback: set close-on-exec via fcntl when SOCK_CLOEXEC is unavailable (e.g. macOS). */
        fcntl(fd, F_SETFD, FD_CLOEXEC);
#endif

        /* Set the socket to non blocking. */
    #ifdef WIN32
        long unsigned int nonBlocking = 1; //any non-zero is nonblocking
        ioctlsocket(fd, FIONBIO, &nonBlocking);
    #else
        fcntl(fd, F_SETFL, O_NONBLOCK);
    #endif

#ifndef WIN32
        /* Set the MSS to a lower than default value to support the increased bytes required for LISP */
        int nMaxSeg = 1300;
        if(setsockopt(fd, IPPROTO_TCP, TCP_MAXSEG, &nMaxSeg, sizeof(nMaxSeg)) == SOCKET_ERROR)
        { //TODO: this fails on OSX systems. Need to find out why
            //debug::error("setsockopt() MSS for connection failed: ", WSAGetLastError());
            //closesocket(nFile);

            //return false;
        }
#endif

        /* Enable TCP keepalive to detect dead connections before NAT/firewall
         * idle timers silently drop the path (typically 30–60 minutes).
         * Default: first probe at 120 s, then every 30 s, give up after 3. */
        TcpKeepalive::ApplyKeepalive(fd);

        /* Open the socket connection for IPv4 / IPv6. */
        if(addrDest.IsIPv4())
        {
            /* Set the socket address from the BaseAddress. */
            struct sockaddr_in sockaddr;
            addrDest.GetSockAddr(&sockaddr);

            {
                LOCK(ADDRESS_MUTEX);

                /* Copy in the new address. */
                addr = BaseAddress(sockaddr);
            }

            /* Connect for non-blocking socket should return SOCKET_ERROR
             * (with last error WSAEWOULDBLOCK/Windows, WSAEINPROGRESS/Linux normally).
             * Then we have to use select below to check if connection was made.
             * If it doesn't return that, it means it connected immediately and connection was successful. (very unusual, but possible)
             */
            RECURSIVE(SOCKET_MUTEX);
            fConnected = (connect(fd, (struct sockaddr*)&sockaddr, sizeof(sockaddr)) != SOCKET_ERROR);
        }
        else
        {
            /* Set the socket address from the BaseAddress. */
            struct sockaddr_in6 sockaddr;
            addrDest.GetSockAddr6(&sockaddr);

            {
                LOCK(ADDRESS_MUTEX);

                /* Copy in the new address. */
                addr = BaseAddress(sockaddr);
            }

            RECURSIVE(SOCKET_MUTEX);
            fConnected = (connect(fd, (struct sockaddr*)&sockaddr, sizeof(sockaddr)) != SOCKET_ERROR);
        }

        /* Handle final socket checks if connection established with no errors. */
        if(!fConnected)
        {
            /* Check for errors. */
            int32_t nError = WSAGetLastError();

            /* We would expect to get WSAEWOULDBLOCK/WSAEINPROGRESS here in the normal case of attempting a connection.
             * Do not mark the socket connected until poll reports completion and SO_ERROR is clear. */
            if(nError == WSAEWOULDBLOCK || nError == WSAEALREADY || nError == WSAEINPROGRESS)
            {
                /* Setup poll objects. */
                pollfd fds[1];
                fds[0].events = POLLOUT;
                fds[0].fd     = fd;

                /* Get the total sleeps to cycle. */
                uint32_t nIterators = (nTimeout / 100) - 1;

                /* The poll result */
                int32_t nPoll = 0;
                for(uint32_t nSeconds = 0; nSeconds < nIterators && !config::fShutdown.load() && nPoll <= 0; ++nSeconds)
                {
#ifdef WIN32
                    nPoll = WSAPoll(&fds[0], 1, 100);
#else
                    nPoll = poll(&fds[0], 1, 100);
#endif

                    /* Check poll for errors. */
                    if(nPoll < 0)
                        debug::log(3, FUNCTION, "poll failed ", addrDest.ToString(), " (", nError, ")");
                }

                /* Check for timeout. */
                if(nPoll == 0)
                {
                    debug::log(3, FUNCTION, "poll timeout ", addrDest.ToString(), " (", nError, ")");
                }
                else if(nPoll > 0)
                {
                    /* Writable/readable is not success. A completed connect can
                     * still carry a kernel error that only SO_ERROR reports. */
                    const int32_t nSocketError = RefreshSocketError();
                    if(nSocketError != 0 || (fds[0].revents & POLLERR) || (fds[0].revents & POLLHUP))
                        debug::log(3, FUNCTION, "Connection failed ", addrDest.ToString(), " (", nSocketError, ")");
                    else
                        fConnected = true;
                }
            }
            else if (nError == WSAEISCONN)
                fConnected = true;
            else
            {
                fConnected = false;
                debug::log(3, FUNCTION, "Connection failed ", addrDest.ToString(), " (", nError, ")");
            }
        }

        /* Handle if our connection failed at this point. */
        if(!fConnected)
        {
            /* No point sending the close notify to the peer as the connection was never established, so just clean up the SSL */
            if(pSSL)
            {
                /* Free the SSL resources */
                SSL_free(pSSL);
                pSSL = nullptr;
            }

            /* Attempt to close the socket our side to clean up resources */
            closesocket(fd);
            fd = INVALID_SOCKET;

            return false;
        }

        /* If the socket connection is established and SSL is enabled then initiate the SSL handshake */
        else if(fConnected && pSSL)
        {
            /* Set our initial SSL context's. */
            SSL_set_fd(pSSL, fd);
            SSL_set_connect_state(pSSL);

            /* Make sure socket errors are in clean state. */
            nError.store(0);

            /* Setup poll objects. */
            pollfd fds[1];
            fds[0].events = POLLOUT;
            fds[0].revents = 0;
            fds[0].fd     = fd;

            /* Only SSL_connect returning 1 completes the handshake; poll is readiness only. */
            int32_t nStatus = 0; //set to poll timeout

            const auto deadline = std::chrono::steady_clock::now() + TLS_HANDSHAKE_TIMEOUT;
            while(!config::fShutdown.load() && nStatus == 0
                  && std::chrono::steady_clock::now() < deadline)
            {
                /* Attempt the outgoing SSL handshake. */
                ClearTLSErrorState();
                const int32_t nConnect = SSL_connect(pSSL);
                const int32_t nSocketError = WSAGetLastError();

                /* Check for a completed handshake. */
                if(nConnect == 1)
                {
                    nStatus = 1;
                    break;
                }

                /* Check our errors internally. */
                const int32_t nErrors =
                    SSL_get_error(pSSL, nConnect);

                /* Check our error messages now. */
                switch(nErrors)
                {
                    /* Wait for the direction requested by SSL_connect. */
                    case SSL_ERROR_WANT_READ:
                    {
                        fds[0].events = POLLIN;
                        break;
                    }

                    case SSL_ERROR_WANT_WRITE:
                    {
                        fds[0].events = POLLOUT;
                        break;
                    }

                    default:
                    {
                        nError.store(nErrors);
                        nStatus = -1;
                        LogTLSFailure("SSL_connect", addrDest, nErrors, nSocketError);
                        break;
                    }
                }

                /* We want to poll the socket while we are waiting for non-blocking state or a timeout */
                if(nStatus == 0)
                {
                    const int nPollTimeout = TLSHandshakePollTimeout(deadline);
#ifdef WIN32
                    const int32_t nPoll = WSAPoll(&fds[0], 1, nPollTimeout);
#else
                    const int32_t nPoll = poll(&fds[0], 1, nPollTimeout);
#endif

                    /* Check poll for errors. */
                    if(nPoll < 0 || (fds[0].revents & (POLLERR | POLLHUP | POLLNVAL)))
                    {
                        debug::log(3, FUNCTION, "SSL Handshake: poll failed for ", addrDest.ToString());
                        nError.store(SOCKET_ERROR);
                        nStatus = -1;
                        break;
                    }
                }
            }

            /* Check for timeout. */
            if(nStatus == 0)
            {
                debug::log(3, FUNCTION, "SSL Handshake: poll timeout for ", addrDest.ToString());
                nError.store(SOCKET_ERROR);
            }

            /* Make sure our socket is in a clean state. */
            if(nStatus != 1) //this is our connected flag
            {
                /* Free the SSL resources */
                SSL_free(pSSL);
                pSSL = nullptr;
                closesocket(fd);
                fd = INVALID_SOCKET;
                return false;
            }
            else
                debug::log(3, FUNCTION, "SSL Connection Established ", SSL_get_cipher(pSSL));
        }

        /* Reset the internal timers. */
        Reset();

        return fConnected;
    }


    /* Poll the socket to check for available data */
    int Socket::Available() const
    {
        RECURSIVE(SOCKET_MUTEX);

    #ifdef WIN32
        long unsigned int nAvailable = 0;
        ioctlsocket(fd, FIONREAD, &nAvailable);
    #else
        uint32_t nAvailable = 0;
        ioctl(fd, FIONREAD, &nAvailable);
    #endif

        /* If using SSL we must also include any bytes in the pending buffer that were not read in the last call to SSL_read . */
        if(pSSL)
        {
            nAvailable += nTLSReadSize - nTLSReadOffset;
            nAvailable += SSL_pending(pSSL);
            if(nAvailable == 0 && (SSL_has_pending(pSSL) || fTLSReadWantsWrite.load()))
                nAvailable = 1;
        }
        else if(miningNoise)
            nAvailable = std::max<size_t>(nAvailable, miningNoise->BufferedPlaintext());

        return nAvailable;
    }

    bool Socket::ReadBuffered() const
    {
        RECURSIVE(SOCKET_MUTEX);
        return (pSSL && (nTLSReadOffset < nTLSReadSize || SSL_has_pending(pSSL)))
            || (miningNoise && miningNoise->BufferedPlaintext() != 0);
    }

    bool Socket::HasBufferedTransport() const
    {
        RECURSIVE(SOCKET_MUTEX);
        return miningNoise || (pSSL && SSL_is_init_finished(pSSL));
    }

    bool Socket::EnableMiningNoise(bool stateless)
    {
        RECURSIVE(SOCKET_MUTEX);
        if(pSSL || miningNoise)
            return false;
        miningNoise = MiningNoiseSocket::Create(stateless);
        return static_cast<bool>(miningNoise);
    }

    Socket::NoiseReadiness Socket::AdvanceMiningNoise()
    {
        RECURSIVE(SOCKET_MUTEX);
        if(!miningNoise)
            return NoiseReadiness::Ready;
        if(miningNoise->Failed())
            return NoiseReadiness::Failed;
        if(!miningNoise->Pending())
            return NoiseReadiness::Ready;

        std::vector<uint8_t> reply;
        const int status = miningNoise->ReceiveHello(fd, reply);
        if(status == 0)
            return NoiseReadiness::Waiting;
        if(status < 0 || WriteWire(reply, reply.size()) < 0)
        {
            if(status < 0)
                nError.store(-status);
            miningNoise->Fail();
            debug::log(2, FUNCTION, "mining Noise handshake failed for ", addr.ToString(), ": ", Error());
            return NoiseReadiness::Failed;
        }
        return NoiseReadiness::ReplySent;
    }

    Socket::NoiseHealth Socket::MiningNoiseHealth() const
    {
        RECURSIVE(SOCKET_MUTEX);
        if(miningNoise && miningNoise->Failed())
            return NoiseHealth::Failed;
        if(miningNoise && miningNoise->Expired())
            return NoiseHealth::TimedOut;
        return NoiseHealth::Healthy;
    }

    bool Socket::HasPartialMiningNoiseRecord() const
    {
        RECURSIVE(SOCKET_MUTEX);
        return miningNoise && miningNoise->PartialRecordBytes() != 0;
    }

    int32_t Socket::ReadNoise(void* data, size_t size)
    {
        if(miningNoise->Failed())
            return -1;
        const size_t nPartialBefore = miningNoise->PartialRecordBytes();
        const int received = miningNoise->Read(fd, data, size);
        if(received < 0)
        {
            nError.store(-received);
            miningNoise->Fail();
            debug::log(2, FUNCTION, "mining Noise read failed for ", addr.ToString(), ": ", Error());
            return -1;
        }
        if(received > 0)
            nReceivedBytes.fetch_add(static_cast<uint64_t>(received));
        if(received > 0 || miningNoise->PartialRecordBytes() > nPartialBefore)
            nLastRecv = runtime::timestamp(true);
        return received;
    }

    int32_t Socket::ReadTLS(void* pData, size_t nBytes)
    {
        if(nBytes == 0)
            return 0;

        if(nTLSReadOffset == nTLSReadSize)
        {
            if(vTLSReadBuffer.empty())
                vTLSReadBuffer.resize(16384);

            /* Keep this buffer and length unchanged across SSL_read retries. */
            ClearTLSErrorState();
            const int32_t nRead = SSL_read(pSSL, vTLSReadBuffer.data(),
                                           static_cast<int>(vTLSReadBuffer.size()));
            const int32_t nSocketError = WSAGetLastError();
            if(nRead <= 0)
            {
                const int32_t nSSLError = SSL_get_error(pSSL, nRead);
                fTLSReadWantsWrite.store(nSSLError == SSL_ERROR_WANT_WRITE);
                if(nSSLError != SSL_ERROR_WANT_READ && nSSLError != SSL_ERROR_WANT_WRITE)
                {
                    const int32_t nFailure = nSSLError == SSL_ERROR_NONE ? SSL_ERROR_SSL : nSSLError;
                    nError.store(nFailure);
                    LogTLSFailure("SSL_read", addr, nFailure, nSocketError);
                }
                return nRead;
            }

            fTLSReadWantsWrite.store(false);
            nTLSReadOffset = 0;
            nTLSReadSize = static_cast<size_t>(nRead);
        }

        const size_t nCopy = std::min(nBytes, nTLSReadSize - nTLSReadOffset);
        std::memcpy(pData, vTLSReadBuffer.data() + nTLSReadOffset, nCopy);
        nTLSReadOffset += nCopy;
        nReceivedBytes.fetch_add(nCopy);
        nLastRecv = runtime::timestamp(true);
        return static_cast<int32_t>(nCopy);
    }


    /* Clear resources associated with socket and return to invalid state. */
    void Socket::Close()
    {
        RECURSIVE(SOCKET_MUTEX);

        if(fd != INVALID_SOCKET)
        {
            if(IsSSL())
            {
                /* Before we can send the SSL_shutdown message we need to determine if the socket is still connected.  If we don't
                   check this, then SSL_shutdown throws an exception when writing to the FD.  The easiest way to check that the
                   non-blocking socket is still connected is to poll it and check for POLLERR / POLLHUP errors */
                pollfd fds[1];
                fds[0].events = POLLIN;
                fds[0].fd = fd;

                /* Poll the socket with 100ms timeout. */
#ifdef WIN32
                WSAPoll(&fds[0], 1, 100);
#else
                poll(&fds[0], 1, 100);
#endif
                /* Check for errors to be certain the socket is still connected */
                if(!(fds[0].revents & POLLERR || fds[0].revents & POLLHUP) )
                    /* Shut down a TLS/SSL connection by sending the "close notify" shutdown alert to the peer. */
                    SSL_shutdown(pSSL);

                /* Clean up the SSL object */
                SSL_free(pSSL);
                pSSL = nullptr;
            }

            closesocket(fd);
        }

        fd = INVALID_SOCKET;
        miningNoise.reset();
        nTLSReadOffset = 0;
        nTLSReadSize = 0;
        fTLSReadWantsWrite.store(false);
    }


    /* Read data from the socket buffer non-blocking */
    int Socket::Read(std::vector<uint8_t> &vData, size_t nBytes)
    {
        RECURSIVE(SOCKET_MUTEX);

        /* Reset the error status */
        if(miningNoise && miningNoise->Failed())
            return -1;
        nError.store(0);

        if(miningNoise)
            return ReadNoise(vData.data(), nBytes);
        if(pSSL)
            return ReadTLS(vData.data(), nBytes);

        int32_t nRead = 0;

        #ifdef WIN32
            nRead = static_cast<int32_t>(recv(fd, (char*)&vData[0], nBytes, MSG_DONTWAIT));
        #else
            nRead = static_cast<int32_t>(recv(fd, (int8_t*)&vData[0], nBytes, MSG_DONTWAIT));
        #endif

        if(nRead < 0)
        {
            const int32_t nSocketError = WSAGetLastError();
            nError.store(nSocketError);
            debug::log(3, FUNCTION, "read failed ", addr.ToString(), " (",
                       nSocketError, " ", SocketErrorMessage(nSocketError), ")");
        }
        else if(nRead > 0)
            nLastRecv = runtime::timestamp(true);

        return nRead;
    }


    /* Read data from the socket buffer non-blocking */
    int32_t Socket::Read(std::vector<int8_t> &vData, size_t nBytes)
    {
        RECURSIVE(SOCKET_MUTEX);

        /* Reset the error status */
        if(miningNoise && miningNoise->Failed())
            return -1;
        nError.store(0);

        if(miningNoise)
            return ReadNoise(vData.data(), nBytes);
        if(pSSL)
            return ReadTLS(vData.data(), nBytes);

        int32_t nRead = 0;

        #ifdef WIN32
            nRead = static_cast<int32_t>(recv(fd, (char*)&vData[0], nBytes, MSG_DONTWAIT));
        #else
            nRead = static_cast<int32_t>(recv(fd, (int8_t*)&vData[0], nBytes, MSG_DONTWAIT));
        #endif

        if(nRead < 0)
        {
            const int32_t nSocketError = WSAGetLastError();
            nError.store(nSocketError);
            debug::log(3, FUNCTION, "read failed ", addr.ToString(), " (",
                       nSocketError, " ", SocketErrorMessage(nSocketError), ")");
        }
        else if(nRead > 0)
            nLastRecv = runtime::timestamp(true);

        return nRead;
    }


    uint64_t Socket::WriteWireSize(size_t nBytes) const
    {
        RECURSIVE(SOCKET_MUTEX);
        return miningNoise ? miningNoise->WireSize(nBytes) : nBytes;
    }

    uint64_t Socket::GetMaxSendBuffer() const
    {
        return config::GetArg("-maxsendbuffer", MAX_SEND_BUFFER);
    }


    /* Write data into the socket buffer non-blocking */
    int32_t Socket::Write(const std::vector<uint8_t>& vData, size_t nBytes)
    {
        return Write(vData, nBytes, false);
    }


    /* Write data into the socket buffer non-blocking */
    int32_t Socket::Write(const std::vector<uint8_t>& vData, size_t nBytes, bool /* fPriority */)
    {
        RECURSIVE(SOCKET_MUTEX);
        if(!miningNoise)
            return WriteWire(vData, nBytes);
        if(miningNoise->Failed())
            return -1;
        if(miningNoise->Pending() || nBytes != vData.size())
        {
            nError.store(EPROTO);
            miningNoise->Fail();
            debug::log(1, FUNCTION, "invalid mining Noise write for ", addr.ToString());
            return -1;
        }
        if(nBytes == 0)
            return 0;

        const uint64_t nLimit = GetMaxSendBuffer();
        const uint64_t nQueued = Buffered();
        const uint64_t nWireSize = miningNoise->WireSize(nBytes);
        if(nQueued > nLimit || nWireSize > nLimit - nQueued
           || nWireSize > static_cast<uint64_t>(std::numeric_limits<int32_t>::max()))
        {
            debug::log(1, FUNCTION, "mining Noise output limit reached for ", addr.ToString());
            return -1;
        }

        std::vector<uint8_t> wire;
        if(!miningNoise->Seal(vData.data(), nBytes, wire))
        {
            nError.store(EPROTO);
            miningNoise->Fail();
            debug::log(1, FUNCTION, "mining Noise encryption failed for ", addr.ToString());
            return -1;
        }

        // Only ciphertext reaches the ordinary ordered overflow buffer.
        if(WriteWire(wire, wire.size()) < 0)
        {
            miningNoise->Fail();
            return -1;
        }
        return static_cast<int32_t>(nBytes);
    }


    int32_t Socket::WriteWire(const std::vector<uint8_t>& vData, size_t nBytes)
    {
        int32_t nSent = 0;

        /* Single critical section covering both the overflow-buffer check and
         * the direct-send path.  The previous design used two separate
         * RECURSIVE(SOCKET_MUTEX) acquisitions, creating a window where
         * Flush() could drain vBuffer between the first unlock and the second
         * lock acquisition, potentially reordering new data ahead of buffered
         * data.  TCP ordering preserves correctness for the TCP case, but the
         * single-section approach is safer for any future transport and removes
         * a redundant lock acquisition on the common (empty buffer) path. */
        {
            /* Must be called only while holding SOCKET_MUTEX. */
            auto bufferedBytes = [this]() -> size_t
            {
                return vBuffer.size() - m_nFlushOffset;
            };

            auto clearStaleFullLatch = [this, &bufferedBytes]()
            {
                if(bufferedBytes() == 0 && fBufferFull.load())
                {
                    bool expected = true;
                    fBufferFull.compare_exchange_strong(expected, false);
                }
            };

            auto appendBuffered = [this, &vData, &bufferedBytes](std::vector<uint8_t>& vTarget)
            {
                vTarget.insert(vTarget.end(), vData.begin(), vData.end());
                nBufferSize.store(bufferedBytes());
            };

            /* Clear stale fBufferFull latch under the lock.  If the buffer
             * has drained to zero since the last Write() but fBufferFull is
             * still set (Flush() returned early on an empty buffer, or a race
             * between nBufferSize.store(0) and fBufferFull.store(false)),
             * reset it now so subsequent Flush() calls don't spin unnecessarily.
             * Use compare_exchange to avoid clobbering a concurrent
             * fBufferFull.store(true) from WritePacket() on another thread. */
            clearStaleFullLatch();

            const size_t nUnsent = vBuffer.size() - m_nFlushOffset;

            /* A partially transmitted packet must finish before any later
             * packet, including control traffic, can be sent. */
            if(nUnsent > 0)
            {
                appendBuffered(vBuffer);
                return static_cast<int32_t>(nBytes);
            }

            /* No outstanding data — attempt a direct non-blocking send. */
            if(pSSL)
            {
                ClearTLSErrorState();
                nSent = static_cast<int32_t>(SSL_write(pSSL, (int8_t*)&vData[0], nBytes));
            }
            else
            {
            #ifdef WIN32
                nSent = static_cast<int32_t>(send(fd, (char*)&vData[0], nBytes, MSG_NOSIGNAL | MSG_DONTWAIT));
            #else
                nSent = static_cast<int32_t>(send(fd, (int8_t*)&vData[0], nBytes, MSG_NOSIGNAL | MSG_DONTWAIT));
            #endif
            }

            /* Handle for error state.  If the socket is only back-pressured
             * (EWOULDBLOCK / WANT_WRITE), preserve the full payload in the
             * overflow buffer so the write-service path can retry it later
             * instead of dropping the packet. */
            if(nSent < 0 || (pSSL && nSent == 0))
            {
                if(pSSL)
                {
                    const int32_t nSocketError = WSAGetLastError();
                    const int32_t nSSLError = SSL_get_error(pSSL, nSent);
                    nError.store(nSSLError);
                    if(nSSLError != SSL_ERROR_WANT_READ && nSSLError != SSL_ERROR_WANT_WRITE)
                        LogTLSFailure("SSL_write", addr, nSSLError, nSocketError);
                }
                else
                    nError = WSAGetLastError();

                if(!Errors())
                {
                    if(pSSL)
                        m_nTLSRetrySize = nBytes;
                    std::vector<uint8_t>& vTarget = vBuffer;
                    size_t& nTargetOffset = m_nFlushOffset;

                    if(nTargetOffset == vTarget.size())
                    {
                        vTarget.clear();
                        nTargetOffset = 0;
                    }

                    vTarget.insert(vTarget.end(), vData.begin(), vData.end());
                    nBufferSize.store(bufferedBytes());

                    return static_cast<int32_t>(nBytes);
                }
                return nSent;
            }

            /* If not all data was sent non-blocking, buffer the remainder. */
            if(nSent != static_cast<int32_t>(vData.size()))
            {
                /* Insert remaining data into the buffer (after any existing bytes,
                 * but since nUnsent == 0 the vector may also be cleared first to
                 * reclaim the space consumed by m_nFlushOffset). */
                std::vector<uint8_t>& vTarget = vBuffer;
                size_t& nTargetOffset = m_nFlushOffset;

                if(nTargetOffset == vTarget.size())
                {
                    vTarget.clear();
                    nTargetOffset = 0;
                }
                vTarget.insert(vTarget.end(), vData.begin() + nSent, vData.end());
                nBufferSize.store(bufferedBytes());

                /* Update last sent time — partial writes still represent forward
                 * progress.  Without this update, DISCONNECT::TIMEOUT_WRITE can
                 * fire spuriously when large mining templates are being sent in
                 * multiple chunks.  nLastSend must reflect any successful send()
                 * to prevent the DataThread from killing the connection. */
                if(nSent > 0)
                    nLastSend = runtime::timestamp(true);

                return nSent;
            }
        }

        /* All data was written to the kernel buffer in one shot. */
        nLastSend = runtime::timestamp(true);
        return nSent;
    }


    /* Flushes data out of the overflow buffer.
     *
     * Drains the buffer in a bounded loop, sending up to MTU bytes per
     * iteration, for at most MAX_FLUSH_CHUNKS iterations (default 4).
     * This caps the maximum time Flush() holds SOCKET_MUTEX, preventing
     * write-side monopolization that starves the DataThread's ReadPacket()
     * path on the same connection.
     *
     * With 4 × 16 KB chunks = 64 KB per Flush() call, a 2 MB buffer
     * requires ~32 Flush() calls.  FLUSH_THREAD wakes on each
     * FLUSH_CONDITION notify and drains incrementally.  Between calls,
     * SOCKET_MUTEX is released, giving ReadPacket() a window to acquire
     * the mutex and process inbound data.
     *
     * The chunk limit is configurable via -maxflushchunks (min 1, max 64).
     *
     * Performance note: instead of erasing sent bytes from the front of
     * vBuffer (O(n) memmove), Flush() advances m_nFlushOffset past sent
     * bytes.  The vector is cleared (and the offset reset) only when all
     * bytes have been consumed.  This makes every Flush() iteration O(1)
     * for the common case and eliminates the per-chunk memmove that was
     * previously O(n) relative to the total buffered size.
     *
     * Returns total bytes sent (≥ 0) or the last send() error (< 0). */
    int Socket::Flush()
    {
        int32_t nTotalSent = 0;

        /* Don't flush if buffer doesn't have any data.
         * Clear any stale fBufferFull flag — the buffer has fully drained so the
         * latch is no longer meaningful.  Without this, a previous overflow can
         * leave fBufferFull permanently set after the buffer empties, causing
         * respond() and other callers to perform unnecessary flush attempts. */
        if(nBufferSize.load() == 0)
        {
            /* Use compare_exchange to avoid clobbering a concurrent
             * fBufferFull.store(true) from WritePacket(). */
            bool expected = true;
            fBufferFull.compare_exchange_strong(expected, false);
            return 0;
        }

        /* maximum transmission unit. */
        const uint32_t MTU = 16384;
        const uint32_t nMaxChunk = std::min((uint32_t)config::GetArg("-maxsendsize", MTU), MTU);

        /* Configurable bounds for per-call chunk limit. */
        static constexpr int64_t MIN_FLUSH_CHUNKS = 1;
        static constexpr int64_t MAX_FLUSH_CHUNKS_LIMIT = 64;
        static constexpr int64_t DEFAULT_FLUSH_CHUNKS = 4;

        /* Maximum chunks per Flush() call — bounds SOCKET_MUTEX hold time.
         * 4 chunks × 16 KB = 64 KB per call.  Remaining data is drained on
         * subsequent FLUSH_THREAD iterations, giving ReadPacket() a window
         * to acquire the mutex between calls. */
        const uint32_t MAX_FLUSH_CHUNKS = static_cast<uint32_t>(
            std::max(MIN_FLUSH_CHUNKS,
                std::min(MAX_FLUSH_CHUNKS_LIMIT,
                    config::GetArg("-maxflushchunks", DEFAULT_FLUSH_CHUNKS))));

        uint32_t nChunksSent = 0;

        /* Bounded-drain loop: send MTU-sized chunks until the buffer is empty,
         * the kernel TCP send buffer is full, or the chunk limit is reached. */
        while(nBufferSize.load() > 0 && nChunksSent < MAX_FLUSH_CHUNKS)
        {
            int32_t  nSent  = 0;
            uint32_t nBytes = 0;

            /* Send one chunk starting from the current read offset. */
            {
                RECURSIVE(SOCKET_MUTEX);

                const size_t nUnsent = vBuffer.size() - m_nFlushOffset;
                if(nUnsent > 0)
                {
                    nBytes = std::min<size_t>(nUnsent, nMaxChunk);
                    if(pSSL && m_nTLSRetrySize != 0)
                        nBytes = static_cast<uint32_t>(m_nTLSRetrySize);
                }
                else
                {
                    nBufferSize.store(0);
                    break;
                }

                std::vector<uint8_t>& vTarget = vBuffer;
                const size_t nOffset = m_nFlushOffset;

                if(pSSL)
                {
                    ClearTLSErrorState();
                    nSent = static_cast<int32_t>(SSL_write(pSSL, (int8_t *)&vTarget[nOffset], nBytes));
                }
                else
                {
                #ifdef WIN32
                    nSent = static_cast<int32_t>(send(fd, (char*)&vTarget[nOffset], nBytes, MSG_NOSIGNAL | MSG_DONTWAIT));
                #else
                    nSent = static_cast<int32_t>(send(fd, (int8_t*)&vTarget[nOffset], nBytes, MSG_NOSIGNAL | MSG_DONTWAIT));
                #endif
                }
                /* Keep the send and offset update in the same critical section
                 * so concurrent flushers cannot send the same bytes twice. */
                if(nSent < 0 || (pSSL && nSent == 0))
                {
                    if(pSSL)
                    {
                        const int32_t nSocketError = WSAGetLastError();
                        const int32_t nSSLError = SSL_get_error(pSSL, nSent);
                        nError.store(nSSLError);
                        if(nSSLError != SSL_ERROR_WANT_READ && nSSLError != SSL_ERROR_WANT_WRITE)
                            LogTLSFailure("SSL_write", addr, nSSLError, nSocketError);
                        if(!Errors())
                            m_nTLSRetrySize = nBytes;
                    }
                    else
                        nError.store(WSAGetLastError());

                    ++nConsecutiveErrors;

                    return (nTotalSent > 0) ? nTotalSent : nSent;
                }

                if(nSent == 0)
                    break;

                m_nTLSRetrySize = 0;
                /* Advance the offset without moving the remaining bytes. */
                size_t& nTargetOffset = m_nFlushOffset;
                nTargetOffset += static_cast<size_t>(nSent);

                if(nTargetOffset >= vTarget.size())
                {
                    /* All bytes sent — compact the vector to reclaim memory. */
                    vTarget.clear();
                    nTargetOffset = 0;
                }

                const size_t nBuffered = vBuffer.size() - m_nFlushOffset;
                nBufferSize.store(nBuffered);

                if(nBuffered == 0)
                {
                    /* Clear fBufferFull now that the buffers are fully drained. */
                    bool expected = true;
                    fBufferFull.compare_exchange_strong(expected, false);
                }
            }

            /* Accumulate total sent and update timers. */
            nTotalSent        += nSent;
            nLastSend          = runtime::timestamp(true);
            nConsecutiveErrors = 0;
            ++nChunksSent;
        }

        return nTotalSent;
    }


    /*  Determines if nTime seconds have elapsed since last Read / Write. */
    bool Socket::Timeout(const uint32_t nTime, const uint8_t nFlags) const
    {
        /* Check for write flags. */
        bool fRet = true;
        if(nFlags & WRITE)
            fRet = (fRet && (runtime::timestamp(true) > uint64_t(nLastSend + nTime)));

        /* Check for read flags. */
        if(nFlags & READ)
            fRet = (fRet && (runtime::timestamp(true) > uint64_t(nLastRecv + nTime)));

        return fRet;
    }


    /* Check that the socket has data that is buffered. */
    uint64_t Socket::Buffered() const
    {
        return nBufferSize.load();
    }


    /*  Checks if is in null state. */
    bool Socket::IsNull() const
    {
        return fd == -1;
    }


    /*  Checks for any flags in the Error Handle. */
    bool Socket::Errors() const
    {
        return error_code() != 0;
    }


    /* Query the kernel for any pending socket error and cache it locally. */
    int32_t Socket::RefreshSocketError()
    {
        RECURSIVE(SOCKET_MUTEX);

        if(fd == INVALID_SOCKET)
            return 0;

        int32_t nPendingError = 0;
        socklen_t nLength = sizeof(nPendingError);

    #ifdef WIN32
        if(getsockopt(fd, SOL_SOCKET, SO_ERROR, reinterpret_cast<char*>(&nPendingError), &nLength) != 0)
    #else
        if(getsockopt(fd, SOL_SOCKET, SO_ERROR, &nPendingError, &nLength) != 0)
    #endif
        {
            const int32_t nGetsockoptError = WSAGetLastError();
            nError = nGetsockoptError;
            return nGetsockoptError;
        }

        if(nPendingError != 0)
            nError = nPendingError;

        return nPendingError;
    }


    /*  Give the message (c-string) of the error in the socket. */
    const char *Socket::Error() const
    {
        if(pSSL)
        {
            switch(error_code())
            {
                case SSL_ERROR_ZERO_RETURN: return "TLS close notification";
                case SSL_ERROR_SSL: return "TLS protocol error";
                case SSL_ERROR_SYSCALL: return "TLS transport error";
                default: return "TLS socket error";
            }
        }

    #ifdef WIN32
        thread_local std::string strSocketError;
        strSocketError = SocketErrorMessage(error_code());
        return strSocketError.c_str();
    #else
        return strerror(error_code());
    #endif
    }


    /* Returns the error of socket if any */
    int Socket::error_code() const
    {
        if(pSSL)
        {
            /* Check for errors from reads or writes. */
            if(nError == SSL_ERROR_WANT_READ || nError == SSL_ERROR_WANT_WRITE)
                return 0;

            return nError;
        }


        /* Check for errors from reads or writes. */
        if(nError == WSAEWOULDBLOCK  || nError == WSAEMSGSIZE  || nError == WSAEINTR  || nError == WSAEINPROGRESS)
            return 0;

        return nError;
    }

    /*  Creates or destroys the SSL object depending on the flag set. */
    void Socket::SetSSL(bool fSSL, SSL_CTX* pContext)
    {
        if(fSSL && pSSL == nullptr)
        {
            nTLSReadOffset = 0;
            nTLSReadSize = 0;
            fTLSReadWantsWrite.store(false);
            pSSL = SSL_new(pContext ? pContext : pSSL_CTX);
            if(pSSL)
                SSL_set_mode(pSSL, SSL_MODE_ACCEPT_MOVING_WRITE_BUFFER);
        }
        else if(pSSL)
        {
            SSL_free(pSSL);
            pSSL = nullptr;
        }
    }


    /* Determines if socket is using SSL encryption. */
    bool Socket::IsSSL() const
    {
        RECURSIVE(SOCKET_MUTEX);
        if(pSSL != nullptr)
            return SSL_is_init_finished(pSSL);

        return false;
    }

}
