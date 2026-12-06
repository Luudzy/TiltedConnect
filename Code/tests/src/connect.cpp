#include <catch2/catch.hpp>

#include "Server.hpp"
#include "Client.hpp"
#include "Packet.hpp"
#include "../../connect/src/PayloadDecode.hpp"
#include <chrono>
#include <iostream>
#include <thread>

using namespace TiltedPhoques;

struct TestServer final : Server
{
    ConnectionId_t Connection = k_HSteamNetConnection_Invalid;
    uint32_t Disconnections = 0;

    void OnUpdate() override
    {
        const std::string data("Hello from server! 111111111111111111111110000000000000000000000000000");

        Packet packet(data.size());
        std::copy_n(data.begin(), data.size(), packet.GetData());

        SendToAll(&packet);
    }

    void OnConsume(const void* apData, const uint32_t aSize, ConnectionId_t aId) override
    {
        std::string str((const char*)apData, aSize);
        std::cout << str << std::endl;
    }

    void OnConnection(ConnectionId_t aId) override
    {
        Connection = aId;
    }

    void OnDisconnection(ConnectionId_t aId, EDisconnectReason aReason) override
    {
        ++Disconnections;
    }
};

struct TestClient final : Client
{
    void OnUpdate() override
    {
    }

    void OnConsume(const void* apData, const uint32_t aSize) override
    {
        //std::cout << static_cast<const char*>(apData) << std::endl;

        const std::string data("Hello from client! 111111111111111111111110000000000000000000000000000");

        Packet packet(data.size());
        std::copy_n(data.begin(), data.size(), packet.GetData());

        Send(&packet);
    }

    void OnConnected() override
    {
        std::cout << "Connected" << std::endl;
    }

    void OnDisconnected(EDisconnectReason aReason) override
    {
        if (aReason == kAborted)
            ++AbortedConnections;
        std::cout << "Disconnected " << aReason << std::endl;
    }

    uint32_t AbortedConnections = 0;
};

TEST_CASE("Connect tests", "[connect]")
{
#ifdef WIN32
    TestServer server;
    REQUIRE(server.Host(12547, 20) == true);
    while (true)
        server.Update();
#else
    TestClient client;
    REQUIRE(client.Connect("127.0.0.1:12547") == true);
    while (true)
        client.Update();
#endif

}

// Admission failures must reach the caller without waiting for a network response.
TEST_CASE("Disconnected transports reject ordinary sends", "[transport.admission]")
{
    const TestClient client;
    const TestServer server;
    Packet packet(1);
    *packet.GetData() = 'x';

    CHECK_FALSE(client.Send(&packet));
    CHECK_FALSE(server.Send(k_HSteamNetConnection_Invalid, &packet));
}

TEST_CASE("Kicking a tracked connection notifies exactly once", "[transport.lifecycle]")
{
    TestServer server;
    TestClient client;
    // GameNetworkingSockets requires an explicit port. Try a bounded test range
    // so another local fixture using the first port does not make this fail.
    for (uint16_t port = 26500; port < 26516 && !server.IsListening(); ++port)
        server.Host(port, 20, false);
    REQUIRE(server.IsListening());
    REQUIRE(client.ConnectByIp("127.0.0.1:" + std::to_string(server.GetPort())));

    const auto cDeadline = std::chrono::steady_clock::now() + std::chrono::seconds(5);
    // Both test endpoints share a callback queue in this process.
    while (server.Connection == k_HSteamNetConnection_Invalid && std::chrono::steady_clock::now() < cDeadline)
        server.Update();

    REQUIRE(server.Connection != k_HSteamNetConnection_Invalid);
    REQUIRE(server.IsAlive(server.Connection));
    server.Kick(server.Connection);
    server.Kick(server.Connection);
    CHECK_FALSE(server.IsAlive(server.Connection));
    CHECK(server.Disconnections == 1);

    client.Close();
    server.Close();
}


TEST_CASE("Cancelled resolved connections leave the client reusable", "[transport.lifecycle]")
{
    TestServer server;
    TestClient client;
    for (uint16_t port = 26516; port < 26532 && !server.IsListening(); ++port)
        server.Host(port, 20, false);
    REQUIRE(server.IsListening());

    const std::string cEndpoint = "127.0.0.1:" + std::to_string(server.GetPort());
    REQUIRE(client.Connect(cEndpoint));
    CHECK_FALSE(client.Connect(cEndpoint));
    CHECK_FALSE(client.ConnectByIp(cEndpoint));
    client.Close();
    client.Close();

    const auto cCancelDeadline = std::chrono::steady_clock::now() + std::chrono::seconds(5);
    while (client.AbortedConnections == 0 && std::chrono::steady_clock::now() < cCancelDeadline)
    {
        client.Update();
        std::this_thread::yield();
    }

    REQUIRE(client.AbortedConnections == 1);
    REQUIRE(client.Connect(cEndpoint));
    const auto cConnectDeadline = std::chrono::steady_clock::now() + std::chrono::seconds(5);
    // Pump the resolver before giving the server sole control of the shared GNS callback queue.
    while (client.GetConnectionStatus().m_eState == k_ESteamNetworkingConnectionState_None &&
           std::chrono::steady_clock::now() < cConnectDeadline)
    {
        client.Update();
        std::this_thread::yield();
    }
    while (server.Connection == k_HSteamNetConnection_Invalid && std::chrono::steady_clock::now() < cConnectDeadline)
    {
        server.Update();
        std::this_thread::yield();
    }

    REQUIRE(server.Connection != k_HSteamNetConnection_Invalid);
    CHECK_FALSE(client.Connect(cEndpoint));
    CHECK_FALSE(client.ConnectByIp(cEndpoint));
    CHECK(server.IsAlive(server.Connection));
    client.Close();
    server.Close();
}

TEST_CASE("Compressed payloads respect the decoder limit", "[transport.payload]")
{
    const std::string input(128, 'a');
    std::string compressed;
    snappy::Compress(input.data(), input.size(), &compressed);

    std::string decoded;
    REQUIRE(DecodeCompressedPayload(compressed.data(), compressed.size(), input.size(), decoded));
    CHECK(decoded == input);

    decoded.clear();
    CHECK_FALSE(DecodeCompressedPayload(compressed.data(), compressed.size(), input.size() - 1, decoded));
    CHECK(decoded.empty());

    REQUIRE(compressed.size() > 1);
    CHECK_FALSE(DecodeCompressedPayload(compressed.data(), compressed.size() - 1, input.size(), decoded));
}
