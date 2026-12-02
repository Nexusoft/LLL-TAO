/*__________________________________________________________________________________________

            Hash(BEGIN(Satoshi[2010]), END(Sunny[2012])) == Videlicet[2014]++

            (c) Copyright The Nexus Developers 2014 - 2026

            Distributed under the MIT software license, see the accompanying
            file COPYING or http://www.opensource.org/licenses/mit-license.php.

            "ad vocem populi" - To the Voice of the People

____________________________________________________________________________________________*/

#pragma once
#ifndef NEXUS_LLP_TEMPLATES_SERVER_H
#define NEXUS_LLP_TEMPLATES_SERVER_H


#include <LLP/templates/data.h>
#include <LLP/include/legacy_address.h>
#include <LLP/include/manager.h>
#include <LLP/include/config.h>
#include <LLP/include/channel_notify_result.h>

#include <Util/types/lock_unique_ptr.h>

#include <map>
#include <condition_variable>
#include <atomic>
#include <thread>
#include <string>
#include <vector>
#include <cstdint>

namespace LLP
{
    extern std::atomic<bool> fManagersStarting;

    struct PeerRecoveryStatus
    {
        bool enabled = false;
        bool suspended = false;
        bool resolving = false;
        bool lastSucceeded = false;
        uint32_t incoming = 0;
        uint32_t outgoing = 0;
        uint32_t eligible = 0;
        uint64_t lastAttempt = 0;
        uint64_t lastSuccess = 0;
        uint64_t retryIn = 0;
        std::string state = "disabled";
    };

    /* forward declarations */
    class AddressManager;
    class DDOS_Filter;
    class InfoAddress;
    typedef struct ssl_st SSL;


    /** Server
     *
     *  Base Class to create a Custom LLP Server.
     *
     *  Protocol Type class must inherit Connection,
     *  and provide a ProcessPacket method.
     *  Optional Events by providing GenericEvent method.
     *
     **/
    template <class ProtocolType>
    class Server
    {
    public:

        /** The internal server configuration variables. **/
        const Config CONFIG;


        /** The DDOS variables. **/
        util::atomic::lock_unique_ptr<std::map<BaseAddress, DDOS_Filter*>> DDOS_MAP;

    private:


        /** The listener socket instance. **/
        std::pair<int32_t, int32_t> hListenBase;


        /** The listener socket instance. **/
        std::pair<int32_t, int32_t> hListenSSL;


        /** Address for handling outgoing connections **/
        AddressManager* pAddressManager;


        /** The data type to keep track of current running threads. **/
        std::vector<DataThread<ProtocolType>*> THREADS_DATA;


        /** Listener Thread for accepting incoming connections. **/
        std::vector<std::thread> THREAD_LISTEN;


        /** Upnp Threads for accepting incoming connections. **/
        std::vector<std::thread> THREAD_UPNP;


        /** Meter Thread for tracking incoming and outgoing packet counts. **/
        std::thread THREAD_METER;


        /** Connection Manager thread. **/
        std::thread THREAD_MANAGER;

        std::atomic<bool> fStopManager{false};
        std::atomic<bool> fRecoveryRequested{false};
        mutable std::mutex RECOVERY_MUTEX;
        PeerRecoveryStatus recoveryStatus;
        AddressManager::SeedResolver seedResolver;


    public:


        /** Constructor **/
        Server(const Config& config, AddressManager::SeedResolver resolver = {});


        /** Default Destructor **/
        virtual ~Server();


        /** Name
         *
         *  Returns the name of the protocol type of this server.
         *
         **/
        std::string Name();


        /** GetPort
         *
         *  Returns the port number for this Server.
         *
         *  @param[in] fSSL.  Flag indicating whether to return the SSL port or not
         *
         **/
        uint16_t GetPort(bool fSSL = false) const;


        /** GetAddressManager
         *
         *  Returns the address manager instance for this server.
         *
         **/
        AddressManager* GetAddressManager() const;

        void RequestPeerRecovery() { fRecoveryRequested.store(true); }
        void RequestManagerStop() { fStopManager.store(true); }
        PeerRecoveryStatus GetPeerRecoveryStatus() const;


        /** AddNode
         *
         *  Add a node address to the internal address manager
         *
         *  @param[in] strAddress	IPv4 Address of outgoing connection
         *
         **/
        void AddNode(const std::string& strAddress, bool fLookup = false);


        /** ConnectNode
         *
         *  Connect a node address to the internal server manager
         *
         *  @param[in] strAddress	IPv4 Address of outgoing connection
         *  @param[out] pNode The node that we have just connected to.
         *  @param[in] fLookup Flag to determine if DNS record should be looked up.
         *
         *  @return true if the connection was established.
         *
         **/
        bool ConnectNode(const std::string& strAddress, std::shared_ptr<ProtocolType> &pNodeRet, bool fLookup = false);


        /** AddConnection
         *
         *  Public Wraper to Add a Connection Manually.
         *
         *  @param[in] strAddress	IPv4 Address of outgoing connection
         *  @param[in] strPort		Port of outgoing connection
         *  @param[in] fSSL         Flag indicating SSL should be used for this connection
         *  @param[in] fLookup		Flag indicating whether address lookup should occur
         *  @param[in] args         Variadic args to forward to the data thread constructor
         *
         *  @return	Returns true on successful, false otherwise
         *
         **/
        template<typename... Args>
        bool AddConnection(const std::string& strAddress, uint16_t nPort, bool fSSL, bool fLookup, Args&&... args)
        {
            /* Initialize DDOS Protection for Incoming IP Address. */
            std::string strHost;
            const BaseAddress addrConnect = UsesPeerTLS()
                ? PeerTLS::Resolve(strAddress, fLookup, strHost) : BaseAddress(strAddress, nPort, fLookup);

            /* Make sure address is valid. */
            if(!addrConnect.IsValid())
            {
                /* Ban the address. */
                if(pAddressManager)
                    pAddressManager->Ban(addrConnect);

                return debug::error(FUNCTION, "Invalid peer endpoint: ", strAddress);
            }


            /* Create new DDOS Filter if Needed. */
            if(CONFIG.ENABLE_DDOS)
            {
                /* Add new filter to map if it doesn't exist. */
                if(!DDOS_MAP->count(addrConnect))
                    DDOS_MAP->emplace(std::make_pair(addrConnect, new DDOS_Filter(CONFIG.DDOS_TIMESPAN)));

                /* DDOS Operations: Only executed when DDOS is enabled. */
                if(!addrConnect.IsLocal() && DDOS_MAP->at(addrConnect)->Banned())
                    return false;
            }

            /* Find a balanced Data Thread to Add Connection to. */
            int32_t nThread = FindThread();
            if(nThread < 0)
                return false;

            /* Select the proper data thread. */
            DataThread<ProtocolType> *dt = THREADS_DATA[nThread];

            /* Attempt the connection. */
            if(!dt->NewConnection(addrConnect, CONFIG.ENABLE_DDOS ? DDOS_MAP->at(addrConnect) : nullptr,
                                  fSSL, strHost, std::forward<Args>(args)...))
            {
                /* Add the address to the address manager if it exists. */
                if(pAddressManager)
                {
                    /* We want to add failures up to a specified limit. */
                    if(pAddressManager->Has(addrConnect))
                        pAddressManager->AddAddress(addrConnect, ConnectState::FAILED);

                }

                return false;
            }

            /* TimeNode records CONNECTED before data-thread publication, so a
             * fast disconnect cannot be overwritten here. */
            if constexpr(!std::is_same_v<ProtocolType, TimeNode>)
                if(pAddressManager)
                    pAddressManager->AddAddress(addrConnect, ConnectState::CONNECTED);

            return true;
        }

        static bool UsesPeerTLS()
        {
            if constexpr(std::is_same_v<ProtocolType, TritiumNode>)
                return PeerTLS::Enabled();
            return false;
        }


        /** GetConnections
         *
         *  Constructs a vector of all active connections across all threads
         *
         *  @return Returns a vector of active connections
         **/
        std::vector<std::shared_ptr<ProtocolType>> GetConnections() const;


        /** NotifyChannelMiners
         *
         *  Broadcast channel-specific notification to subscribed miners on this server lane.
         *  Called from MinerPushDispatcher::BroadcastChannel() for each lane separately.
         *
         *  Server-side filtering ensures only miners subscribed to the specific channel
         *  receive notifications.  Logs include channel, lane, and miner count for
         *  de-duplication verification.
         *
         *  @param[in] nChannel    Channel that advanced (1=Prime, 2=Hash)
         *
         *  @return ChannelNotifyResult with notified and per-reason skip counts.
         *          nSkippedWrongChannel is expected to be non-zero when miners on the
         *          other channel are connected (e.g. all miners are Prime, so the Hash
         *          broadcast skips them — this is normal, not a failure).
         *
         *  @note This method is only meaningful for StatelessMinerConnection and Miner servers.
         *        For other protocol types, it will be a no-op that returns {0,0,0,0}.
         *
         **/
        ChannelNotifyResult NotifyChannelMiners(uint32_t nChannel);


        /** GetConnectionCount
         *
         *  Get the number of active connection pointers from data threads.
         *
         *  @return Returns the count of active connections
         *
         **/
        uint32_t GetConnectionCount(const uint8_t nFlags = FLAGS::ALL);


        /** Get Connection
         *
         *  Select lowest latency and currently open connection
         *
         **/
        std::shared_ptr<ProtocolType> GetConnection();


        /** Get Connection
         *
         *  Select a random and currently open connection
         *
         **/
        std::shared_ptr<ProtocolType> RandomConnection();


        /** Get Connection
         *
         *  Get the best connection based on latency
         *
         *  @param[in] pairExclude The connection that should be excluded from the search.
         *
         **/
        std::shared_ptr<ProtocolType> GetConnection(const std::pair<uint32_t, uint32_t>& pairExclude);


        /** Get Connection
         *
         *  Get the best connection based on data thread index.
         *
         **/
        std::shared_ptr<ProtocolType> GetConnection(const uint32_t nDataThread, const uint32_t nDataIndex);


        /** Relay
         *
         *  Relays data to all nodes on the network.
         *
         **/
        template<typename MessageType, typename... Args>
        void Relay(const MessageType& message, Args&&... args)
        {
            /* Relay message to each data thread, which will relay message to each connection of each data thread */
            for(uint16_t nThread = 0; nThread < CONFIG.MAX_THREADS; ++nThread)
                THREADS_DATA[nThread]->Relay(message, args...);
        }


        /** Relay_
         *
         *  Relays raw binary data to the network. Accepts only binary stream pre-serialized.
         *
         **/
        template<typename MessageType>
        void _Relay(const MessageType& message, const DataStream& ssData)
        {
            /* Relay message to each data thread, which will relay message to each connection of each data thread */
            for(uint16_t nThread = 0; nThread <CONFIG.MAX_THREADS; ++nThread)
                THREADS_DATA[nThread]->_Relay(message, ssData);
        }


        /** GetAddresses
         *
         *  Get the active connection pointers from data threads.
         *
         *  @return Returns the list of active connections in a vector.
         *
         **/
        std::vector<LegacyAddress> GetAddresses();


        /** DisconnectAll
        *
        *  Notifies all data threads to disconnect their connections
        *
        **/
        void DisconnectAll();


        /** Disconnect
         *
         *  Force a connection disconnect and cleanup server connections.
         *
         *  @param[in] nDataThread The data thread index.
         *  @param[in] nDataIndex The index to remove for.
         *
         **/
        void Disconnect(const uint32_t nDataThread, const uint32_t nDataIndex);


        /** NotifyTriggers
         *
         *  Release all pending triggers from BlockingMessages
         *
         **/
        void NotifyTriggers();


        /** NotifyEvent
         *
         *  Tell the server an event has occured to wake up thread if it is sleeping. This can be used to orchestrate communication
         *  among threads if a strong ordering needs to be guaranteed.
         *
         **/
        void NotifyEvent();


        /** SSLEnabled
         *
         *  Returns true if SSL is enabled for this server
         *
         **/
        bool SSLEnabled();


        /** SSLRequired
         *
         *  Returns true if SSL is required for this server
         *
         **/
        bool SSLRequired();


        /** CloseListening
         *
         *  Closes the listening sockets.
         *
         **/
        void CloseListening();


        /** OpenListening
         *
         *  Restarts the listening sockets.
         *
         **/
        void OpenListening();


    private:


        /** Manager
         *
         *  Address Manager Thread.
         *
         **/
        void Manager();


        /** FindThread
         *
         *  Determine the first thread with the least amount of active connections.
         *  This keeps them load balanced across all server threads.
         *
         *  @return Returns the index of the found thread. or -1 if not found.
         *
         **/
        int32_t FindThread();


        /** ListeningThread
         *
         *  Main Listening Thread of LLP Server. Handles new Connections and
         *  DDOS associated with Connection if enabled.
         *
         *  @param[in] fIPv4 Flag indicating to listen on the IPv4 interface
         *  @param[in] fSSL Flag indicating that connections should use SSL
         *
         **/
        void ListeningThread(bool fIPv4, bool fSSL);


        /** BindListenPort
         *
         *  Bind connection to a listening port.
         *
         *  @param[in] hListenBase The socket to bind to
         *  @param[in] nPort The port to listen on
         *  @param[in] fIPv4 Flag indicating the connection is IPv4
         *  @param[in] fRemote Flag indicating that the socket should listen on all interfaced (true) or local only (false)
         *
         *  @return
         *
         **/
        bool BindListenPort(int32_t & hListenBase, uint16_t nPort, bool fIPv4, bool fRemote);


        /** Meter
         *
         *  LLP Meter Thread. Tracks the Requests / Second.
         *
         **/
        void Meter();


        /** UPnP
         *
         *  LLP UPnP listener thread to open up our listening ports.
         *
         *  @param[in] nPort The port number that we are using.
         *
         **/
        void UPnP(const uint16_t nPort);


        /** get_listening_socket
         *
         *  Gets the listening socket handle
         *
         *  @param[in] nPort The port to listen on
         *  @param[in] fIPv4 Flag indicating the connection is IPv4
         *
         *  @return the listening socket handle
         *
         **/
        SOCKET get_listening_socket(bool fIPv4, bool fSSL);

    };
}

#endif
