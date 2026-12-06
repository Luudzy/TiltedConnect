#include <chrono>
#include <cstdlib>
#include <utility>
#include "Client.hpp"
#include "PayloadDecode.hpp"
#include "SteamInterface.hpp"
#include <steam/isteamnetworkingutils.h>
#include <cassert>
#include <TiltedCore/Buffer.hpp>
#include <uv.h>
#include "Packet.hpp"
#include <google/protobuf/stubs/port.h>
#include <snappy.h>

namespace TiltedPhoques
{
    static thread_local Client* s_pClient = nullptr;

    namespace
    {
        void CloseResolverLoop(uv_loop_t* apLoop) noexcept
        {
            const int cResult = uv_loop_close(apLoop);
            assert(cResult == 0);
            if (cResult == 0)
                std::free(apLoop);
        }

        void DrainResolverLoop(void* apData) noexcept
        {
            auto* pLoop = static_cast<uv_loop_t*>(apData);
            uv_run(pLoop, UV_RUN_DEFAULT);
            CloseResolverLoop(pLoop);
        }

        bool DrainResolverLoopOnWorker(uv_loop_t* apLoop) noexcept
        {
            // A resolver still inside getaddrinfo can run past client destruction. The worker
            // owns only the orphaned libuv loop and releases it after the final completion.
            uv_thread_t worker{};
            if (uv_thread_create(&worker, DrainResolverLoop, apLoop) != 0)
                return false;

#ifdef _WIN32
            CloseHandle(worker);
#else
            pthread_detach(worker);
#endif
            return true;
        }
    }

    Client::Client() noexcept
    {
        SteamInterface::Acquire();

        m_connection = k_HSteamNetConnection_Invalid;
        m_pInterface = SteamNetworkingSockets();

        auto* pLoop = static_cast<uv_loop_t*>(std::malloc(sizeof(uv_loop_t)));
        if (pLoop && uv_loop_init(pLoop) == 0)
        {
            pLoop->data = this;
            m_pLoop = pLoop;
        }
        else if (pLoop)
        {
            std::free(pLoop);
        }
    }

    Client::~Client()
    {
        if (m_connection != k_HSteamNetConnection_Invalid)
            m_pInterface->CloseConnection(m_connection, 0, nullptr, false);

        if (auto* pLoop = static_cast<uv_loop_t*>(m_pLoop))
        {
            // The private loop must survive pending requests, and its completion must
            // never reach a destroyed client. Try to reclaim an already completed result inline.
            pLoop->data = nullptr;
            if (m_pHandle)
            {
                uv_cancel(static_cast<uv_req_t*>(m_pHandle));
                uv_run(pLoop, UV_RUN_NOWAIT);
            }

            if (!uv_loop_alive(pLoop))
                CloseResolverLoop(pLoop);
            else if (!DrainResolverLoopOnWorker(pLoop))
                DrainResolverLoop(pLoop);
        }

        SteamInterface::Release();
    }

    Client::Client(Client&& aRhs) noexcept
        : Client()
    {
        *this = std::move(aRhs);
    }

    Client& Client::operator=(Client&& aRhs) noexcept
    {
        std::swap(m_connection, aRhs.m_connection);
        std::swap(m_pInterface, aRhs.m_pInterface);
        std::swap(m_clock, aRhs.m_clock);
        std::swap(m_lastStatisticsPoint, aRhs.m_lastStatisticsPoint);
        std::swap(m_currentMessageReceiveTime, aRhs.m_currentMessageReceiveTime);
        std::swap(m_currentFrame, aRhs.m_currentFrame);
        std::swap(m_previousFrame, aRhs.m_previousFrame);
        std::swap(m_pLoop, aRhs.m_pLoop);
        std::swap(m_pHandle, aRhs.m_pHandle);
        std::swap(m_resolveCancelled, aRhs.m_resolveCancelled);

        if (m_pLoop)
            static_cast<uv_loop_t*>(m_pLoop)->data = this;
        if (aRhs.m_pLoop)
            static_cast<uv_loop_t*>(aRhs.m_pLoop)->data = &aRhs;

        return *this;
    }

    void Client::SteamNetConnectionStatusChangedCallback(SteamNetConnectionStatusChangedCallback_t* apInfo)
    {
        if (!apInfo || apInfo->m_hConn == k_HSteamNetConnection_Invalid) [[unlikely]]
            return;

        if (s_pClient) [[likely]]
        {
            s_pClient->OnSteamNetConnectionStatusChanged(apInfo);
        }
    }

    bool Client::Connect(const std::string& acEndpoint) noexcept
    {
        if (!m_pLoop || m_pHandle || m_connection != k_HSteamNetConnection_Invalid)
            return false;

        static auto GetAddrInfoCallback = [](uv_getaddrinfo_t* apHandle, int aStatus, struct addrinfo* apResult)
        {
            SteamNetworkingIPAddr remoteAddress{};
            bool valid = false;

            auto* pClient = static_cast<Client*>(apHandle->loop->data);
            const bool cCancelled = pClient && std::exchange(pClient->m_resolveCancelled, false);
            if (pClient)
                pClient->m_pHandle = nullptr;

            if (pClient && !cCancelled && aStatus == 0 && apResult)
            {
                switch (apResult->ai_family)
                {
                case AF_INET:
                {
                    const auto port = ntohs(reinterpret_cast<sockaddr_in*>(apResult->ai_addr)->sin_port);
                    remoteAddress.SetIPv4(ntohl(reinterpret_cast<sockaddr_in*>(apResult->ai_addr)->sin_addr.s_addr), port);
                    valid = true;
                } break;
                case AF_INET6:
                {
                    const auto port = ntohs(reinterpret_cast<sockaddr_in6*>(apResult->ai_addr)->sin6_port);
                    remoteAddress.SetIPv6(reinterpret_cast<sockaddr_in6*>(apResult->ai_addr)->sin6_addr.s6_addr, port);
                    valid = true;
                } break;
                }
            }

            if (apResult)
                uv_freeaddrinfo(apResult);
            std::free(apHandle);

            if (!pClient)
                return;

            if (cCancelled || aStatus == UV_ECANCELED)
            {
                pClient->OnDisconnected(kAborted);
                return;
            }

            if (!valid)
            {
                pClient->OnDisconnected(kCannotResolve);
                return;
            }

            const auto cConnectResult = pClient->Connect(remoteAddress);
            if (!cConnectResult)
            {
                pClient->OnDisconnected(kLocalProblem);
            }
        };

        const auto pos = acEndpoint.find_last_of(':');
        auto* pHandle = static_cast<uv_getaddrinfo_t*>(std::malloc(sizeof(uv_getaddrinfo_t)));
        if (!pHandle)
            return false;

        std::string endpoint = acEndpoint;
        std::string serviceName = "25681";
        if(pos != std::string::npos)
        {
            serviceName = acEndpoint.c_str() + 1 + pos;
            endpoint = endpoint.substr(0, pos);
        }

        const int cScheduleResult = uv_getaddrinfo(static_cast<uv_loop_t*>(m_pLoop), pHandle, GetAddrInfoCallback,
                                                  endpoint.c_str(), serviceName.c_str(), nullptr);
        if (cScheduleResult != 0)
        {
            std::free(pHandle);
            return false;
        }

        m_pHandle = pHandle;
        return true;
    }

    bool Client::Connect(const SteamNetworkingIPAddr& acEndpoint) noexcept
    {
        if (m_pHandle || m_connection != k_HSteamNetConnection_Invalid)
            return false;

        SteamNetworkingConfigValue_t opt = {};
        opt.SetPtr(k_ESteamNetworkingConfig_Callback_ConnectionStatusChanged, reinterpret_cast<void*>(&SteamNetConnectionStatusChangedCallback));
        m_connection = m_pInterface->ConnectByIPAddress(acEndpoint, 1, &opt);

        return m_connection != k_HSteamNetConnection_Invalid;
    }

    bool Client::ConnectByIp(const std::string& acEndpoint) noexcept
    {
        SteamNetworkingIPAddr remoteAddress{};
        remoteAddress.ParseString(acEndpoint.c_str());

        return Connect(remoteAddress);
    }

    void Client::Close() noexcept
    {
        if (m_pHandle)
        {
            if (!m_resolveCancelled)
            {
                m_resolveCancelled = true;
                uv_cancel(static_cast<uv_req_t*>(m_pHandle));
            }
            return;
        }

        if (m_connection != k_HSteamNetConnection_Invalid)
        {
            m_pInterface->CloseConnection(m_connection, 0, nullptr, true);
            m_connection = k_HSteamNetConnection_Invalid;

            m_clock.Reset();

            OnDisconnected(kAborted);
        }
    }

    void Client::Update() noexcept
    {
        m_clock.Update();

        if (m_clock.GetCurrentTick() - m_lastStatisticsPoint >= 1000)
        {
            m_lastStatisticsPoint = m_clock.GetCurrentTick();
            m_previousFrame = m_currentFrame;
            m_currentFrame = {};
        }

        s_pClient = this;
        m_pInterface->RunCallbacks();
        if (m_pLoop)
            uv_run(static_cast<uv_loop_t*>(m_pLoop), UV_RUN_NOWAIT);
        s_pClient = nullptr;

        while (m_connection != k_HSteamNetConnection_Invalid)
        {
            ISteamNetworkingMessage* pIncomingMsg = nullptr;
            const auto cMessageCount = m_pInterface->ReceiveMessagesOnConnection(m_connection, &pIncomingMsg, 1);
            if (cMessageCount <= 0 || pIncomingMsg == nullptr)
            {
                // TODO: Handle error when messageCount < 0
                break;
            }

            m_currentFrame.RecvBytes += pIncomingMsg->GetSize();
            m_currentFrame.UncompressedRecvBytes += pIncomingMsg->GetSize();

            m_currentMessageReceiveTime = pIncomingMsg->GetTimeReceived();
            HandleMessage(pIncomingMsg->GetData(), pIncomingMsg->GetSize());

            pIncomingMsg->Release();
        }

        OnUpdate();
    }

    bool Client::Send(Packet* apPacket, const EPacketFlags acPacketFlags) const noexcept
    {
        m_currentFrame.UncompressedSentBytes += apPacket->m_size;

        if (apPacket->m_pData[0] == kPayload)
        {
            std::string data;
            snappy::Compress(apPacket->GetData(), apPacket->GetSize(), &data);

            if (data.size() < apPacket->GetSize())
            {
                apPacket->m_pData[0] = kCompressedPayload;
                std::copy(std::begin(data), std::end(data), apPacket->GetData());
                apPacket->m_size = (data.size() + 1) & 0xFFFFFFFF;
            }
        }

        m_currentFrame.SentBytes += apPacket->m_size;

        return m_pInterface->SendMessageToConnection(m_connection, apPacket->m_pData, apPacket->m_size,
            ToSteamSendFlags(acPacketFlags), nullptr) == k_EResultOK;
    }

    bool Client::IsConnected() const noexcept
    {
        if (m_connection != k_HSteamNetConnection_Invalid)
        {
            SteamNetConnectionInfo_t info{};
            if (m_pInterface->GetConnectionInfo(m_connection, &info))
            {
                if(info.m_eState == k_ESteamNetworkingConnectionState_Connected)
                {
                    return GetClock().IsSynchronized();
                }
            }
        }

        return false;
    }

    SteamNetConnectionRealTimeStatus_t Client::GetConnectionStatus() const noexcept
    {
        SteamNetConnectionRealTimeStatus_t status{};

        if (m_connection != k_HSteamNetConnection_Invalid)
        {
            m_pInterface->GetConnectionRealTimeStatus(m_connection, &status, 0, nullptr);
        }

        return status;
    }

    Client::Statistics Client::GetStatistics() const noexcept
    {
        return m_previousFrame;
    }

    const SynchronizedClock& Client::GetClock() const noexcept
    {
        return m_clock;
    }

    SteamNetworkingMicroseconds Client::GetCurrentMessageReceiveTime() const noexcept
    {
        return m_currentMessageReceiveTime;
    }

    void Client::OnSteamNetConnectionStatusChanged(SteamNetConnectionStatusChangedCallback_t* apInfo)
    {
        // A queued terminal callback can outlive Close() or a later Connect().
        if (apInfo->m_hConn != m_connection)
            return;

        switch (apInfo->m_info.m_eState)
        {
        case k_ESteamNetworkingConnectionState_None:
            break;
        case k_ESteamNetworkingConnectionState_ClosedByPeer:
        case k_ESteamNetworkingConnectionState_ProblemDetectedLocally:
        {
            m_pInterface->CloseConnection(m_connection, 0, nullptr, false);
            m_connection = k_HSteamNetConnection_Invalid;

            m_clock.Reset();

            if (apInfo->m_eOldState == k_ESteamNetworkingConnectionState_Connecting)
            {
                OnDisconnected(kTimeout);
            }
            else if (apInfo->m_info.m_eState == k_ESteamNetworkingConnectionState_ProblemDetectedLocally)
            {
                OnDisconnected(kLocalProblem);
            }
            else
            {
                OnDisconnected(kKicked);
            }

            break;
        }
        case k_ESteamNetworkingConnectionState_Connecting:
            break;
        case k_ESteamNetworkingConnectionState_Connected:
            // We don't notify here, wait for clock sync
            break;
        default:
            break;
        }
    }

    void Client::HandleMessage(const void* apData, uint32_t aSize) noexcept
    {
        if (aSize <= 1)
            return;

        auto pData = static_cast<const uint8_t*>(apData);

        const auto cOpcode = pData[0];

        pData += 1;
        aSize -= 1;

        switch (cOpcode)
        {
        case kPayload:
            if (aSize <= kMaxServerPayloadSize)
                OnConsume(pData, aSize);
            break;
        case kServerTime:
            HandleServerTime(pData, aSize);
            break;
        case kCompressedPayload:
            HandleCompressedPayload(pData, aSize);
            break;
        default:
            break;
        }
    }

    void Client::HandleServerTime(const void* apData, uint32_t aSize) noexcept
    {
        if (aSize < 8)
            return;

        const auto cConnectionStatus = GetConnectionStatus();

        const auto cServerTime = google::protobuf::BigEndian::Load64(apData);
        const auto cWasSynchronized = GetClock().IsSynchronized();

        // The message may have waited out a long frame before Update() got to it, the server's time moved on meanwhile
        const auto cMessageAge = (SteamNetworkingUtils()->GetLocalTimestamp() - m_currentMessageReceiveTime) / 1000;

        m_clock.Synchronize(cServerTime, cConnectionStatus.m_nPing, cMessageAge > 0 ? static_cast<uint32_t>(cMessageAge) : 0u);

        if (!cWasSynchronized)
            OnConnected();
    }

    void Client::HandleCompressedPayload(const void* apData, uint32_t aSize) noexcept
    {
        std::string data;
        if (!DecodeCompressedPayload(static_cast<const char*>(apData), aSize, kMaxServerPayloadSize, data))
            return;

        m_currentFrame.UncompressedRecvBytes -= aSize;
        const uint32_t cDecodedSize = static_cast<uint32_t>(data.size());
        m_currentFrame.UncompressedRecvBytes += cDecodedSize;
        OnConsume(data.data(), cDecodedSize);
    }
}
