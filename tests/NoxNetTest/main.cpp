// NoxNetTest: standalone end-to-end test suite for NoxNet (without a window or GPU) --
// NetServer / NetClient over LoopbackTransport and GnsTransport (real UDP on 127.0.0.1, ports 7100-7260):
// handshake & refusals, game messages, network emulation, kick, handshake timeout, garbage, dead links,
// server shutdown, reader fuzz, transform quantization, delta snapshots, relevancy grid, bandwidth budgets,
// lag compensation, physics replication, animation codec, prediction, clock/interpolation, and INetWorldAdapter replication.
#include "NoxNet/NoxNet.h"

#include <algorithm>
#include <atomic>
#include <cmath>
#include <cstdio>
#include <cstring>
#include <format>
#include <functional>
#include <random>
#include <set>
#include <thread>
#include <unordered_map>
#include <unordered_set>
#include <vector>

using namespace NoxNet;

static int s_Failures = 0;
static int s_Checks = 0;
#define CHECK(condition, ...)                                                                                                          \
    do {                                                                                                                               \
        ++s_Checks;                                                                                                                    \
        if (!(condition)) { ++s_Failures; std::printf("FAIL %s:%d: %s -- %s\n", __FILE__, __LINE__, #condition, std::format(__VA_ARGS__).c_str()); } \
        else std::printf("ok   %s\n", std::format(__VA_ARGS__).c_str());                                                               \
    } while (0)

static NetCompatibility Game(uint64_t checksum = 0x1234, uint32_t protocol = ProtocolVersion, std::string name = "Facerun")
{
    NetCompatibility c;
    c.Protocol = protocol;
    c.ProjectName = name;
    c.ContentChecksum = checksum;
    return c;
}

// Runs server / clients for up to `seconds` or until `done` (~1 ms steps, like a frame loop).
static bool Pump(NetServer* server, std::vector<NetClient*> clients, double seconds, const std::function<bool()>& done)
{
    const double until = NetNow() + seconds;
    while (NetNow() < until)
    {
        if (server) { server->Update(); server->Flush(); }
        for (NetClient* client : clients) { client->Update(); client->Flush(); }
        if (done && done())
            return true;
        std::this_thread::sleep_for(std::chrono::milliseconds(1));
    }
    return done ? done() : true;
}

static std::unique_ptr<NetTransport> MakeTransport(bool loopback, TransportConfig config = {})
{
    return CreateTransport(loopback, config);
}

static std::string Address(bool loopback, uint16_t port)
{
    return loopback ? std::format("loopback:{}", port) : std::format("127.0.0.1:{}", port);
}

static constexpr uint8_t GameMessage = static_cast<uint8_t>(MessageType::FirstGameMessage);

static void TestHandshake(bool loopback, uint16_t port)
{
    std::printf("\n== handshake (%s)\n", loopback ? "loopback" : "GNS");
    NetServerConfig sc;
    sc.Port = port;
    sc.ServerName = "Test Server";
    sc.Compatibility = Game();
    NetServer server(sc);
    server.FillWelcome = [](NetWelcome& w) { w.ServerTick = 4242; w.SceneHandle = 0xABCDEF; };
    int joined = 0;
    server.OnClientJoined = [&](const NetClientInfo&) { ++joined; };
    CHECK(server.AddTransport(MakeTransport(loopback)), "server listens on {}", port);

    NetClientConfig cc;
    cc.Compatibility = Game();
    cc.PlayerName = "Alice";
    NetClient client(cc);
    NetWelcome got;
    client.OnConnected = [&](const NetWelcome& w) { got = w; };
    CHECK(client.Connect(Address(loopback, port)), "client starts connecting");
    const double start = NetNow();
    Pump(&server, { &client }, 5.0, [&] { return client.IsConnected() && joined == 1; });
    CHECK(client.IsConnected(), "client connected in {:.1f} ms", (NetNow() - start) * 1000.0);
    CHECK(got.Client == 1 && got.ServerTick == 4242 && got.SceneHandle == 0xABCDEF && got.ServerName == "Test Server" && got.TickRate == 60,
          "welcome: client {}, tick {}, scene {:x}, '{}'", got.Client, got.ServerTick, got.SceneHandle, got.ServerName);
    CHECK(server.GetClients().size() == 1 && server.GetClients()[0].Name == "Alice", "server lists 'Alice'");

    // Game messages both ways.
    std::vector<uint32_t> atServer, atClient;
    server.OnMessage = [&](const NetClientInfo& from, uint8_t type, NetReader& reader)
    {
        if (type != GameMessage) return;
        const uint32_t value = reader.ReadU32();
        atServer.push_back(value);
        NetWriter echo;
        echo.WriteU8(GameMessage);
        echo.WriteU32(value * 2);
        server.Send(from.Id, echo.GetData(), Delivery::Reliable);
    };
    client.OnMessage = [&](uint8_t type, NetReader& reader) { if (type == GameMessage) atClient.push_back(reader.ReadU32()); };
    for (uint32_t i = 0; i < 100; ++i)
    {
        NetWriter w;
        w.WriteU8(GameMessage);
        w.WriteU32(i);
        client.Send(w.GetData(), Delivery::Reliable);
    }
    Pump(&server, { &client }, 5.0, [&] { return atClient.size() == 100; });
    bool ordered = atServer.size() == 100 && atClient.size() == 100;
    for (uint32_t i = 0; ordered && i < 100; ++i)
        ordered = atServer[i] == i && atClient[i] == 2 * i;
    CHECK(ordered, "100 reliable messages there and back, in order ({} / {})", atServer.size(), atClient.size());
    CHECK(!client.Send(std::vector<uint8_t>{ 5 }, Delivery::Reliable), "a session-type message is refused by Send");

    // The client leaves: the server hears Quit.
    DisconnectReason leftReason = DisconnectReason::None;
    server.OnClientLeft = [&](const NetClientInfo&, DisconnectReason r, const std::string&) { leftReason = r; };
    client.Disconnect();
    Pump(&server, { &client }, 5.0, [&] { return leftReason != DisconnectReason::None; });
    CHECK(leftReason == DisconnectReason::Quit, "server: client left with '{}'", ToString(leftReason));
    CHECK(server.GetClients().empty(), "server has no clients");
}

static void TestEmulation(bool loopback, uint16_t port)
{
    std::printf("\n== emulation: 40 ms lag each way, 10 ms jitter, 20 %% loss (%s)\n", loopback ? "loopback" : "GNS");
    NetServerConfig sc;
    sc.Port = port;
    sc.Compatibility = Game();
    NetServer server(sc);
    CHECK(server.AddTransport(MakeTransport(loopback)), "listening");
    NetClientConfig cc;
    cc.Compatibility = Game();
    NetClient client(cc);
    client.Connect(Address(loopback, port));
    Pump(&server, { &client }, 5.0, [&] { return client.IsConnected(); });
    CHECK(client.IsConnected(), "connected without emulation");

    const NetEmulation emulation{ 40.0f, 10.0f, 20.0f };
    server.SetEmulation(emulation);
    client.SetEmulation(emulation);

    uint32_t received = 0;
    std::vector<double> roundTrips;
    double sentAt = 0.0;
    server.OnMessage = [&](const NetClientInfo& from, uint8_t, NetReader& reader)
    {
        NetWriter w;
        w.WriteU8(GameMessage);
        w.WriteU32(reader.ReadU32());
        server.Send(from.Id, w.GetData(), Delivery::Unreliable);
    };
    client.OnMessage = [&](uint8_t, NetReader& reader) { reader.ReadU32(); ++received; roundTrips.push_back(NetNow() - sentAt); };
    int lost = 0;
    for (uint32_t i = 0; i < 40; ++i)
    {
        const uint32_t before = received;
        NetWriter w;
        w.WriteU8(GameMessage);
        w.WriteU32(i);
        sentAt = NetNow();
        client.Send(w.GetData(), Delivery::Unreliable);
        if (!Pump(&server, { &client }, 0.6, [&] { return received > before; }))
            ++lost;
    }
    std::sort(roundTrips.begin(), roundTrips.end());
    const double median = roundTrips.empty() ? 0.0 : roundTrips[roundTrips.size() / 2] * 1000.0;
    CHECK(median >= 80.0 && median <= 160.0, "unreliable round trip median {:.0f} ms (expected 80-160: 2 x 40 lag + jitter)", median);
    CHECK(lost >= 4 && lost <= 26, "{} of 40 unreliable round trips lost (expected ~14: 1 - 0.8^2)", lost);
    const ConnectionStats stats = client.GetStats();
    std::printf("     transport ping %d ms, quality local %.2f remote %.2f, out %.0f B/s in %.0f B/s\n", stats.PingMs, stats.QualityLocal,
                stats.QualityRemote, stats.OutBytesPerSecond, stats.InBytesPerSecond);
    CHECK(stats.PingMs >= 60 && stats.PingMs <= 250, "transport reports ping {} ms", stats.PingMs);

    std::vector<uint32_t> order;
    server.OnMessage = [&](const NetClientInfo&, uint8_t, NetReader& reader) { order.push_back(reader.ReadU32()); };
    const double start = NetNow();
    for (uint32_t i = 0; i < 500; ++i)
    {
        NetWriter w;
        w.WriteU8(GameMessage);
        w.WriteU32(i);
        w.WriteBytes(std::vector<uint8_t>(200, static_cast<uint8_t>(i)));
        client.Send(w.GetData(), Delivery::Reliable);
    }
    Pump(&server, { &client }, 20.0, [&] { return order.size() == 500; });
    bool inOrder = order.size() == 500;
    for (uint32_t i = 0; inOrder && i < 500; ++i)
        inOrder = order[i] == i;
    CHECK(inOrder, "500 reliable messages under 20 % loss arrive complete and in order ({} in {:.2f} s)", order.size(), NetNow() - start);
    server.SetEmulation({});
    client.SetEmulation({});
}

static void TestRefusals(bool loopback, uint16_t port)
{
    std::printf("\n== refusals (%s)\n", loopback ? "loopback" : "GNS");
    NetServerConfig sc;
    sc.Port = port;
    sc.MaxClients = 1;
    sc.Compatibility = Game();
    NetServer server(sc);
    CHECK(server.AddTransport(MakeTransport(loopback)), "listening");

    auto attempt = [&](NetCompatibility compatibility, DisconnectReason expected, const char* what)
    {
        NetClientConfig cc;
        cc.Compatibility = compatibility;
        NetClient client(cc);
        DisconnectReason reason = DisconnectReason::None;
        std::string text;
        client.OnDisconnected = [&](DisconnectReason r, const std::string& t) { reason = r; text = t; };
        client.Connect(Address(loopback, port));
        Pump(&server, { &client }, 5.0, [&] { return reason != DisconnectReason::None; });
        CHECK(reason == expected && !client.IsConnected(), "{}: '{}' ({})", what, ToString(reason), text);
    };
    attempt(Game(0x1234, 99), DisconnectReason::VersionMismatch, "other protocol");
    attempt(Game(0x9999), DisconnectReason::ContentMismatch, "other content checksum");
    attempt(Game(0x1234, ProtocolVersion, "OtherGame"), DisconnectReason::ContentMismatch, "other project");
    CHECK(server.GetClients().empty(), "nobody joined");

    NetClientConfig cc;
    cc.Compatibility = Game();
    NetClient first(cc);
    first.Connect(Address(loopback, port));
    Pump(&server, { &first }, 5.0, [&] { return first.IsConnected(); });
    CHECK(first.IsConnected(), "first client joined");
    NetClient second(cc);
    DisconnectReason reason = DisconnectReason::None;
    second.OnDisconnected = [&](DisconnectReason r, const std::string&) { reason = r; };
    second.Connect(Address(loopback, port));
    Pump(&server, { &first, &second }, 5.0, [&] { return reason != DisconnectReason::None; });
    CHECK(reason == DisconnectReason::ServerFull, "second client: '{}' ({})", ToString(reason), second.GetLastDisconnectText());
    CHECK(first.IsConnected(), "first client still connected");

    DisconnectReason kicked = DisconnectReason::None;
    std::string kickText;
    first.OnDisconnected = [&](DisconnectReason r, const std::string& t) { kicked = r; kickText = t; };
    CHECK(server.Kick(server.GetClients()[0].Id, "too much lag"), "kick");
    Pump(&server, { &first }, 5.0, [&] { return kicked != DisconnectReason::None; });
    CHECK(kicked == DisconnectReason::Kicked && kickText == "too much lag", "kicked client: '{}' ({})", ToString(kicked), kickText);
}

struct RawPeer final : TransportListener
{
    std::unique_ptr<NetTransport> Transport;
    ConnectionHandle Connection = InvalidConnection;
    bool Connected = false;
    bool Ended = false;
    CloseInfo Close;
    void OnTransportConnected(ConnectionHandle, bool) override { Connected = true; }
    void OnTransportDisconnected(ConnectionHandle, const CloseInfo& info) override { Ended = true; Close = info; }
    void OnTransportMessage(ConnectionHandle, std::span<const uint8_t>) override {}
};

static void TestBadClients(bool loopback, uint16_t port)
{
    std::printf("\n== handshake time-out and garbage (%s)\n", loopback ? "loopback" : "GNS");
    NetServerConfig sc;
    sc.Port = port;
    sc.HandshakeTimeoutSeconds = 1.0f;
    sc.Compatibility = Game();
    NetServer server(sc);
    CHECK(server.AddTransport(MakeTransport(loopback)), "listening");

    auto run = [&](RawPeer& raw, double seconds, const std::function<void()>& onConnected)
    {
        bool sent = false;
        const double until = NetNow() + seconds;
        while (NetNow() < until && !raw.Ended)
        {
            server.Update();
            raw.Transport->Poll(raw);
            if (raw.Connected && !sent) { sent = true; if (onConnected) onConnected(); raw.Transport->Flush(); }
            std::this_thread::sleep_for(std::chrono::milliseconds(1));
        }
    };

    RawPeer silent;
    silent.Transport = MakeTransport(loopback);
    silent.Connection = silent.Transport->Connect(Address(loopback, port));
    const double start = NetNow();
    run(silent, 5.0, nullptr);
    CHECK(silent.Ended && silent.Close.AppReason == static_cast<uint32_t>(DisconnectReason::HandshakeTimeout),
          "a silent connection is dropped after {:.2f} s: reason {} ({})", NetNow() - start, silent.Close.AppReason, silent.Close.Text);

    RawPeer garbage;
    garbage.Transport = MakeTransport(loopback);
    garbage.Connection = garbage.Transport->Connect(Address(loopback, port));
    run(garbage, 5.0, [&] { std::vector<uint8_t> junk = { 1, 0xde, 0xad }; garbage.Transport->Send(garbage.Connection, junk, Delivery::Reliable); });
    CHECK(garbage.Ended && garbage.Close.AppReason == static_cast<uint32_t>(DisconnectReason::ProtocolError),
          "a garbage Hello is refused: reason {} ({})", garbage.Close.AppReason, garbage.Close.Text);
}

static void TestTimeouts(bool loopback, uint16_t port)
{
    std::printf("\n== time-outs (%s)\n", loopback ? "loopback" : "GNS");
    TransportConfig fast;
    fast.ConnectTimeoutSeconds = 2.0f;
    fast.TimeoutSeconds = 2.0f;

    {
        NetClientConfig cc;
        cc.Compatibility = Game();
        cc.Transport = fast;
        NetClient client(cc);
        DisconnectReason reason = DisconnectReason::None;
        client.OnDisconnected = [&](DisconnectReason r, const std::string&) { reason = r; };
        client.Connect(Address(loopback, static_cast<uint16_t>(port + 1)));
        const double start = NetNow();
        Pump(nullptr, { &client }, 6.0, [&] { return reason != DisconnectReason::None; });
        CHECK(reason == DisconnectReason::ConnectionFailed, "no server: '{}' after {:.1f} s ({})", ToString(reason), NetNow() - start,
              client.GetLastDisconnectText());
    }

    NetServerConfig sc;
    sc.Port = port;
    sc.Compatibility = Game();
    sc.Transport = fast;
    NetServer server(sc);
    CHECK(server.AddTransport(MakeTransport(loopback, fast)), "listening");
    NetClientConfig cc;
    cc.Compatibility = Game();
    cc.Transport = fast;
    NetClient client(cc);
    client.Connect(Address(loopback, port));
    Pump(&server, { &client }, 5.0, [&] { return client.IsConnected(); });
    CHECK(client.IsConnected(), "joined");
    DisconnectReason clientReason = DisconnectReason::None, serverReason = DisconnectReason::None;
    client.OnDisconnected = [&](DisconnectReason r, const std::string&) { clientReason = r; };
    server.OnClientLeft = [&](const NetClientInfo&, DisconnectReason r, const std::string&) { serverReason = r; };
    server.SetEmulation({ 0.0f, 0.0f, 100.0f });
    client.SetEmulation({ 0.0f, 0.0f, 100.0f });
    const double start = NetNow();
    std::vector<uint8_t> tick = { GameMessage, 0, 0, 0, 0 };
    Pump(&server, { &client }, 8.0, [&]
    {
        server.Broadcast(tick, Delivery::Unreliable);
        client.Send(tick, Delivery::Unreliable);
        return clientReason != DisconnectReason::None && serverReason != DisconnectReason::None;
    });
    CHECK(clientReason == DisconnectReason::TimedOut && serverReason == DisconnectReason::TimedOut,
          "dead link: client '{}', server '{}' after {:.1f} s", ToString(clientReason), ToString(serverReason), NetNow() - start);
    server.SetEmulation({});
    client.SetEmulation({});

    NetClient idle(cc);
    idle.Connect(Address(loopback, port));
    Pump(&server, { &idle }, 5.0, [&] { return idle.IsConnected(); });
    CHECK(idle.IsConnected(), "idle client joined");
    Pump(&server, { &idle }, 1.5, nullptr);
    DisconnectReason idleReason = DisconnectReason::None;
    serverReason = DisconnectReason::None;
    idle.OnDisconnected = [&](DisconnectReason r, const std::string&) { idleReason = r; };
    server.SetEmulation({ 0.0f, 0.0f, 100.0f });
    idle.SetEmulation({ 0.0f, 0.0f, 100.0f });
    const double idleStart = NetNow();
    Pump(&server, { &idle }, 8.0, [&] { return idleReason != DisconnectReason::None && serverReason != DisconnectReason::None; });
    CHECK(idleReason == DisconnectReason::TimedOut && serverReason == DisconnectReason::TimedOut,
          "dead idle link: client '{}', server '{}' after {:.1f} s", ToString(idleReason), ToString(serverReason), NetNow() - idleStart);
    server.SetEmulation({});
    idle.SetEmulation({});
}

static void TestShutdown(bool loopback, uint16_t port)
{
    std::printf("\n== server shutdown (%s)\n", loopback ? "loopback" : "GNS");
    NetClientConfig cc;
    cc.Compatibility = Game();
    NetClient client(cc);
    DisconnectReason reason = DisconnectReason::None;
    client.OnDisconnected = [&](DisconnectReason r, const std::string&) { reason = r; };
    {
        NetServerConfig sc;
        sc.Port = port;
        sc.Compatibility = Game();
        auto server = std::make_unique<NetServer>(sc);
        server->AddTransport(MakeTransport(loopback));
        client.Connect(Address(loopback, port));
        Pump(server.get(), { &client }, 5.0, [&] { return client.IsConnected(); });
        CHECK(client.IsConnected(), "joined");
        server.reset();
    }
    Pump(nullptr, { &client }, 5.0, [&] { return reason != DisconnectReason::None; });
    CHECK(reason == DisconnectReason::ServerShutdown, "client: '{}' ({})", ToString(reason), client.GetLastDisconnectText());
}

static void TestReaderFuzz()
{
    std::printf("\n== reader fuzz\n");
    std::mt19937 random(7);
    int accepted = 0;
    for (int i = 0; i < 200000; ++i)
    {
        std::vector<uint8_t> bytes(random() % 48);
        for (uint8_t& b : bytes) b = static_cast<uint8_t>(random());
        if (i % 3 == 0 && bytes.size() >= 8)
        {
            const uint32_t magic = ProtocolMagic, protocol = ProtocolVersion;
            std::memcpy(bytes.data(), &magic, 4);
            std::memcpy(bytes.data() + 4, &protocol, 4);
        }
        NetReader reader(bytes);
        NetHello hello;
        accepted += ReadHello(reader, hello) ? 1 : 0;
        NetReader reader2(bytes);
        NetWelcome welcome;
        ReadWelcome(reader2, welcome);
    }
    CHECK(true, "200000 random Hello/Welcome parses without a crash ({} random ones were well-formed)", accepted);

    NetWriter writer;
    writer.WriteVarU64(0); writer.WriteVarU64(127); writer.WriteVarU64(128); writer.WriteVarU64(UINT64_MAX);
    writer.WriteString("hello"); writer.WriteFloat(-1.5f); writer.WriteU16(0xBEEF);
    NetReader reader(writer.GetData());
    const bool roundTrip = reader.ReadVarU64() == 0 && reader.ReadVarU64() == 127 && reader.ReadVarU64() == 128 &&
                           reader.ReadVarU64() == UINT64_MAX && reader.ReadString(16) == "hello" && reader.ReadFloat() == -1.5f &&
                           reader.ReadU16() == 0xBEEF && reader.IsAtEnd();
    CHECK(roundTrip, "writer/reader round trip");
    NetReader shortReader(std::span(writer.GetData().data(), 3));
    shortReader.ReadVarU64(); shortReader.ReadVarU64(); shortReader.ReadVarU64(); shortReader.ReadVarU64();
    CHECK(shortReader.IsFailed() && shortReader.ReadU32() == 0, "a cut message fails the reader and reads zeros");
}

static void TestQuantize()
{
    std::printf("\n== transform quantization\n");
    std::mt19937 random(99);
    std::uniform_real_distribution<double> near(-1.0e4, 1.0e4), far(-1.0e9, 1.0e9);
    const double quantum = 0.01;
    double worstPosition = 0.0;
    size_t worstBytes = 0, nearBytes = 0;
    for (int i = 0; i < 100000; ++i)
    {
        const glm::dvec3 position = i % 2 ? glm::dvec3(near(random), near(random), near(random)) : glm::dvec3(far(random), far(random), far(random));
        const std::vector<uint8_t> bytes = EncodePosition(position, quantum);
        glm::dvec3 decoded(0.0);
        if (!DecodePosition(bytes, quantum, decoded)) { worstPosition = 1e30; break; }
        const glm::dvec3 error = glm::abs(decoded - position);
        worstPosition = std::max({ worstPosition, error.x, error.y, error.z });
        worstBytes = std::max(worstBytes, bytes.size());
        if (i % 2) nearBytes = std::max(nearBytes, bytes.size());
    }
    CHECK(worstPosition <= quantum * 0.5 + 1e-6, "positions up to 10^9 units: worst error {:.4f} (half a step: {:.4f}); at most {} bytes, {} within 100 m",
          worstPosition, quantum * 0.5, worstBytes, nearBytes);

    std::normal_distribution<float> gauss;
    float worstDegrees = 0.0f;
    for (int i = 0; i < 100000; ++i)
    {
        const glm::quat rotation = glm::normalize(glm::quat(gauss(random), gauss(random), gauss(random), gauss(random)));
        glm::quat decoded;
        const std::vector<uint8_t> bytes = EncodeRotation(rotation);
        if (bytes.size() != 7 || !DecodeRotation(bytes, decoded)) { worstDegrees = 1e9f; break; }
        const glm::dvec4 a = glm::normalize(glm::dvec4(rotation.x, rotation.y, rotation.z, rotation.w));
        const glm::dvec4 b = glm::normalize(glm::dvec4(decoded.x, decoded.y, decoded.z, decoded.w));
        const double dot = std::min(1.0, std::abs(glm::dot(a, b)));
        worstDegrees = std::max(worstDegrees, static_cast<float>(2.0 * std::acos(dot) * 57.29577951308232));
    }
    CHECK(worstDegrees < 0.01f, "rotations in 7 bytes: worst error {:.4f} degrees", worstDegrees);

    glm::dvec3 untouched(1.0, 2.0, 3.0);
    const std::vector<uint8_t> cut = { 0x80 };
    glm::quat rotationUntouched(1, 0, 0, 0);
    const std::vector<uint8_t> badRotation = { 7, 0, 0, 0, 0, 0, 0 };
    glm::vec3 scale(1.0f);
    const std::vector<uint8_t> nanScale = EncodeScale(glm::vec3(std::nanf(""), 1.0f, 1.0f));
    const bool refused = !DecodePosition(cut, quantum, untouched) && untouched == glm::dvec3(1.0, 2.0, 3.0) &&
                         !DecodeRotation(badRotation, rotationUntouched) && !DecodeScale(nanScale, scale) && scale == glm::vec3(1.0f);
    glm::dvec3 nanPosition(0.0);
    const bool nanSafe = DecodePosition(EncodePosition(glm::dvec3(std::nan(""), 5.0, 0.0), quantum), quantum, nanPosition) && nanPosition.y == 5.0;
    CHECK(refused && nanSafe, "malformed bytes leave the transform as it was; a NaN position is sent as 0");
}

struct PredictionRun
{
    size_t Corrections = 0;
    size_t Acknowledged = 0;
    double WorstError = 0.0;
    double FinalGap = 0.0;
    glm::dvec3 PushError{ 0.0 };
};

static PredictionRun RunPrediction(int latencyTicks, int jitterTicks, float loss, int pushAtTick, uint32_t seed)
{
    std::mt19937 random(seed);
    auto chance = [&](float p) { return std::uniform_real_distribution<float>(0.0f, 1.0f)(random) < p; };
    const float dt = 1.0f / 60.0f;
    auto step = [&](glm::dvec3 position, const InputFrame& input) { return position + glm::dvec3(input.Move) * static_cast<double>(dt); };

    struct Message { int DeliverAt; std::vector<uint8_t> Bytes; };
    std::vector<Message> toServer, toClient;
    PredictionHistory history;
    InputQueue queue;
    glm::dvec3 client(0.0), server(0.0);
    uint32_t sequence = 0;
    uint32_t newestSnapshot = 0;
    PredictionRun run;
    const int moveTicks = 1200, totalTicks = 1500;
    for (int tick = 1; tick <= totalTicks; ++tick)
    {
        InputFrame input;
        input.Sequence = ++sequence;
        if (tick <= moveTicks)
        {
            const float angle = static_cast<float>((tick / 50) % 8) * 0.785f;
            input.Move = glm::vec3(std::cos(angle), 0.0f, std::sin(angle)) * 500.0f;
        }
        client = step(client, input);
        history.Record(input, client);
        NetWriter inputs;
        WriteInputs(inputs, 42, history.NewestInputs(InputRedundancy));
        if (!chance(loss))
            toServer.push_back({ tick + latencyTicks + (jitterTicks ? static_cast<int>(random() % (jitterTicks + 1)) : 0),
                                 std::vector<uint8_t>(inputs.GetData().begin(), inputs.GetData().end()) });

        std::stable_sort(toServer.begin(), toServer.end(), [](const Message& a, const Message& b) { return a.DeliverAt < b.DeliverAt; });
        while (!toServer.empty() && toServer.front().DeliverAt <= tick)
        {
            NetReader reader(toServer.front().Bytes);
            reader.ReadU8();
            NetId entity = 0;
            std::vector<InputFrame> frames;
            if (ReadInputs(reader, entity, frames))
                queue.Push(frames);
            toServer.erase(toServer.begin());
        }
        for (const InputFrame& frame : queue.Take(MaxInputsPerTick))
            server = step(server, frame);
        if (tick == pushAtTick)
            server.x += 100.0;
        if (tick % 2 == 0 && !chance(loss))
        {
            NetWriter snapshot;
            snapshot.WriteU32(queue.GetLastProcessed());
            snapshot.WriteBytes(EncodePosition(server, 0.01));
            toClient.push_back({ tick + latencyTicks + (jitterTicks ? static_cast<int>(random() % (jitterTicks + 1)) : 0),
                                 std::vector<uint8_t>(snapshot.GetData().begin(), snapshot.GetData().end()) });
        }

        std::stable_sort(toClient.begin(), toClient.end(), [](const Message& a, const Message& b) { return a.DeliverAt < b.DeliverAt; });
        while (!toClient.empty() && toClient.front().DeliverAt <= tick)
        {
            NetReader reader(toClient.front().Bytes);
            const uint32_t acknowledged = reader.ReadU32();
            glm::dvec3 position;
            DecodePosition(reader.ReadBytes(reader.GetRemaining()), 0.01, position);
            toClient.erase(toClient.begin());
            if (acknowledged <= newestSnapshot || acknowledged == 0)
                continue;
            newestSnapshot = acknowledged;
            ++run.Acknowledged;
            glm::dvec3 error(0.0);
            std::optional<std::vector<InputFrame>> replay = history.Reconcile(acknowledged, position, 0.02, &error);
            if (!replay)
                continue;
            ++run.Corrections;
            run.WorstError = std::max(run.WorstError, glm::length(error));
            if (glm::length(error) > 50.0)
                run.PushError = error;
            client = position;
            for (const InputFrame& frame : *replay)
            {
                client = step(client, frame);
                history.Rewrite(frame.Sequence, client);
            }
        }
    }
    run.FinalGap = glm::distance(client, server);
    return run;
}

static void TestPrediction()
{
    std::printf("\n== prediction and reconciliation\n");
    {
        PredictionRun run = RunPrediction(6, 0, 0.0f, 0, 1);
        CHECK(run.Corrections == 0 && run.FinalGap < 0.02, "100 ms each way, no jitter or loss: {} snapshots checked, {} corrections, final gap {:.3f}",
              run.Acknowledged, run.Corrections, run.FinalGap);
    }
    {
        PredictionRun run = RunPrediction(5, 4, 0.05f, 0, 2);
        CHECK(run.FinalGap < 0.02 && run.Corrections == 0,
              "83-150 ms each way, 5 % loss: {} corrections in {} snapshots, final gap {:.3f}",
              run.Corrections, run.Acknowledged, run.FinalGap);
    }
    {
        PredictionRun run = RunPrediction(6, 0, 0.0f, 600, 3);
        CHECK(run.Corrections >= 1 && run.Corrections <= 2 && run.FinalGap < 0.02,
              "a push only the server saw: {} correction(s), final gap {:.3f}", run.Corrections, run.FinalGap);
        CHECK(std::abs(run.WorstError - 100.0) < 0.05 && std::abs(run.PushError.x - 100.0) < 0.05 && std::abs(run.PushError.y) < 0.05,
              "the correction reports error ({:.2f} {:.2f} {:.2f}) (the push: +100 x)", run.PushError.x, run.PushError.y, run.PushError.z);
    }

    NetWriter writer;
    InputFrame bad;
    bad.Sequence = 1;
    bad.Move.x = std::nanf("");
    WriteInputs(writer, 7, std::span(&bad, 1));
    NetReader reader(writer.GetData());
    reader.ReadU8();
    NetId entity = 0;
    std::vector<InputFrame> frames;
    CHECK(!ReadInputs(reader, entity, frames), "an input with a NaN is refused");
}

static void TestClockAndInterpolation()
{
    std::printf("\n== clock and interpolation\n");
    std::mt19937 random(5);
    NetClock clock;
    InterpolationBuffer buffer;
    const double speed = 300.0;
    struct Arrival { double At; uint64_t Tick; };
    std::vector<Arrival> arrivals;
    for (uint64_t tick = 0; tick < 60 * 20; tick += 2)
        arrivals.push_back({ tick / 60.0 + 0.050 + std::uniform_real_distribution<double>(0.0, 0.030)(random), tick });
    std::sort(arrivals.begin(), arrivals.end(), [](const Arrival& a, const Arrival& b) { return a.At < b.At; });

    size_t next = 0;
    double worstClockError = 0.0, worstStepError = 0.0, previousX = -1e30;
    size_t backwards = 0, frames = 0;
    const double frame = 1.0 / 144.0;
    for (double now = 0.0; now < 20.0; now += frame)
    {
        while (next < arrivals.size() && arrivals[next].At <= now)
        {
            const Arrival& arrival = arrivals[next++];
            clock.OnSnapshot(arrival.Tick, arrival.At, 60.0f);
            PoseSample sample;
            sample.Tick = static_cast<double>(arrival.Tick);
            sample.Position = glm::dvec3(speed * arrival.Tick / 60.0, 0.0, 0.0);
            buffer.Add(sample);
        }
        if (!clock.IsValid() || now < 3.0)
            continue;
        worstClockError = std::max(worstClockError, std::abs(clock.GetServerTick(now) - (now - 0.050) * 60.0));
        PoseSample pose;
        if (!buffer.Sample(clock.GetServerTick(now) - 4.0, 6.0, 500.0, pose))
            continue;
        if (pose.Position.x < previousX - 1e-9)
            ++backwards;
        if (previousX > -1e29)
            worstStepError = std::max(worstStepError, std::abs((pose.Position.x - previousX) - speed * frame));
        previousX = pose.Position.x;
        ++frames;
    }
    CHECK(worstClockError < 1.5, "the clock follows the earliest arrivals (50-80 ms jitter): worst error {:.2f} ticks", worstClockError);
    CHECK(backwards == 0 && worstStepError < speed * frame * 0.5, "{} frames drawn between snapshots: never backwards, worst step error {:.2f} units",
          frames, worstStepError);

    InterpolationBuffer jump;
    jump.Add({ 0.0, glm::dvec3(0.0) });
    jump.Add({ 2.0, glm::dvec3(10000.0, 0.0, 0.0) });
    PoseSample pose;
    jump.Sample(1.0, 6.0, 500.0, pose);
    CHECK(pose.Position.x == 10000.0, "a 100 m jump between two snapshots is a teleport");
}

static void TestSnapshots()
{
    std::printf("\n== snapshots: per-entity acknowledged states, 30 %% loss and reordering both ways\n");
    std::mt19937 random(1234);
    auto chance = [&](float p) { return std::uniform_real_distribution<float>(0.0f, 1.0f)(random) < p; };
    auto randomBlob = [&](size_t maxSize) { std::vector<uint8_t> blob(1 + random() % maxSize); for (uint8_t& b : blob) b = static_cast<uint8_t>(random()); return blob; };

    WorldState world;
    NetId nextId = 1000;
    std::unordered_map<NetId, std::vector<EntityStatePtr>> history;
    auto spawn = [&]()
    {
        auto state = std::make_shared<EntityState>();
        state->Prefab = random() % 3 == 0 ? 0 : 0xAB00 + random() % 4;
        state->Owner = random() % 4;
        const size_t properties = 1 + random() % 5;
        for (size_t index = 0; index < properties; ++index)
            state->Properties.push_back(randomBlob(index == 0 ? 24 : 8));
        history[nextId].push_back(state);
        world.Entities[nextId++] = state;
    };
    for (int i = 0; i < 40; ++i)
        spawn();

    SnapshotSender sender;
    SnapshotReceiver receiver;
    struct InFlight { int DeliverAt; std::vector<uint8_t> Bytes; };
    std::vector<InFlight> toClient, toServer;
    size_t applied = 0, stale = 0, malformed = 0, invented = 0, bytes = 0, fullBytes = 0;
    WorldState clientWorld;
    const int lossyTicks = 600, totalTicks = 700;
    for (int tick = 1; tick <= totalTicks; ++tick)
    {
        const bool lossy = tick <= lossyTicks;
        world.Tick = static_cast<uint64_t>(tick);
        for (auto it = world.Entities.begin(); it != world.Entities.end();)
        {
            if (lossy && chance(0.01f)) { it = world.Entities.erase(it); continue; }
            if (lossy && chance(0.2f))
            {
                auto changed = std::make_shared<EntityState>(*it->second);
                changed->Properties[random() % changed->Properties.size()] = randomBlob(16);
                if (chance(0.05f)) changed->Owner = random() % 4;
                if (chance(0.02f)) changed->Properties.push_back(randomBlob(8));
                it->second = changed;
                history[it->first].push_back(changed);
            }
            ++it;
        }
        if (lossy && chance(0.3f))
            spawn();

        NetWriter out;
        sender.Write(world, out);
        bytes += out.GetSize();
        {
            SnapshotSender full;
            NetWriter fullOut;
            full.Write(world, fullOut);
            fullBytes += fullOut.GetSize();
        }
        if (!lossy || !chance(0.3f))
            toClient.push_back({ tick + (lossy ? static_cast<int>(random() % 5) : 0), std::vector<uint8_t>(out.GetData().begin(), out.GetData().end()) });

        std::stable_sort(toClient.begin(), toClient.end(), [](const InFlight& a, const InFlight& b) { return a.DeliverAt < b.DeliverAt; });
        while (!toClient.empty() && toClient.front().DeliverAt <= tick)
        {
            NetReader reader(toClient.front().Bytes);
            reader.ReadU8();
            WorldState decoded;
            uint32_t sequence = 0;
            switch (receiver.Read(reader, decoded, sequence))
            {
            case SnapshotReceiver::Result::Applied:
            {
                ++applied;
                for (const auto& [id, state] : decoded.Entities)
                {
                    const auto& states = history[id];
                    invented += std::any_of(states.begin(), states.end(), [&](const EntityStatePtr& s) { return *s == *state; }) ? 0 : 1;
                }
                clientWorld = decoded;
                NetWriter ack;
                receiver.WriteAck(ack);
                if (!lossy || !chance(0.3f))
                    toServer.push_back({ tick + (lossy ? static_cast<int>(random() % 5) : 0), std::vector<uint8_t>(ack.GetData().begin(), ack.GetData().end()) });
                break;
            }
            case SnapshotReceiver::Result::Stale: ++stale; break;
            case SnapshotReceiver::Result::Malformed: ++malformed; break;
            }
            toClient.erase(toClient.begin());
        }
        std::stable_sort(toServer.begin(), toServer.end(), [](const InFlight& a, const InFlight& b) { return a.DeliverAt < b.DeliverAt; });
        while (!toServer.empty() && toServer.front().DeliverAt <= tick)
        {
            NetReader reader(toServer.front().Bytes);
            reader.ReadU8();
            uint32_t newest = 0, bits = 0;
            if (ReadSnapshotAck(reader, newest, bits))
                sender.Acknowledge(newest, bits);
            toServer.erase(toServer.begin());
        }
    }
    CHECK(malformed == 0 && invented == 0 && receiver.GetUnknownChanges() == 0,
          "{} snapshots applied, every state valid ({} invented, {} malformed, {} unknown); {} stale skipped",
          applied, invented, malformed, receiver.GetUnknownChanges(), stale);
    bool converged = clientWorld.Entities.size() == world.Entities.size();
    for (const auto& [id, state] : world.Entities)
    {
        auto found = clientWorld.Entities.find(id);
        converged = converged && found != clientWorld.Entities.end() && *found->second == *state;
    }
    CHECK(converged, "after loss stops the client holds the server's world ({} entities)", world.Entities.size());
    CHECK(bytes * 2 < fullBytes, "deltas: {} KB sent, {} KB without them ({:.0f} %)", bytes / 1024, fullBytes / 1024, 100.0 * bytes / fullBytes);

    SnapshotReceiver fuzzed;
    size_t accepted = 0;
    for (int i = 0; i < 100000; ++i)
    {
        std::vector<uint8_t> junk(random() % 64);
        for (uint8_t& b : junk) b = static_cast<uint8_t>(random());
        NetReader reader(junk);
        WorldState decoded;
        uint32_t sequence = 0;
        accepted += fuzzed.Read(reader, decoded, sequence) == SnapshotReceiver::Result::Applied ? 1 : 0;
    }
    CHECK(true, "100000 random snapshots read without a crash ({} well-formed)", accepted);
}

static void TestRelevancy()
{
    std::printf("\n== relevancy: spatial grid, timeout, level visibility\n");
    std::mt19937 random(77);
    auto uniform = [&](double a, double b) { return std::uniform_real_distribution<double>(a, b)(random); };
    std::vector<RelevancyEntity> entities(20000);
    for (size_t index = 0; index < entities.size(); ++index)
    {
        RelevancyEntity& entity = entities[index];
        entity.Id = 1000 + index;
        entity.Position = { uniform(-200000.0, 200000.0), uniform(-500.0, 3000.0), uniform(-200000.0, 200000.0) };
        entity.CullDistance = index % 97 == 0 ? 1000000.0 : uniform(2000.0, 30000.0);
        entity.Owner = index % 13 == 0 ? static_cast<ClientId>(1 + random() % 64) : InvalidClientId;
        entity.AlwaysRelevant = index % 501 == 0;
        entity.OnlyRelevantToOwner = index % 211 == 0;
        entity.Level = index % 5 == 0 ? 11 + random() % 4 : 0;
        entity.Priority = 1.0f + static_cast<float>(index % 3);
    }
    const std::unordered_set<uint64_t> streamed{ 11, 12, 13 };
    RelevancyGrid grid;
    grid.Build(entities, streamed, 5000.0);

    std::vector<std::unordered_set<uint64_t>> levels(64);
    std::vector<RelevancyViewer> viewers(64);
    for (size_t client = 0; client < viewers.size(); ++client)
    {
        viewers[client].Client = static_cast<ClientId>(client + 1);
        for (int position = 0; position < 1 + static_cast<int>(client % 3); ++position)
            viewers[client].Positions.push_back({ uniform(-200000.0, 200000.0), 0.0, uniform(-200000.0, 200000.0) });
        for (uint64_t level : { 11, 12, 13 })
            if (random() % 2)
                levels[client].insert(level);
        viewers[client].Levels = &levels[client];
    }
    size_t mismatched = 0, total = 0, smallest = SIZE_MAX, largest = 0;
    std::vector<RelevantEntity> relevant;
    for (const RelevancyViewer& viewer : viewers)
    {
        grid.Query(viewer, relevant);
        std::set<NetId> fromGrid;
        for (const RelevantEntity& entry : relevant)
            fromGrid.insert(entities[entry.Index].Id);
        std::set<NetId> expected;
        for (const RelevancyEntity& entity : entities)
            if (grid.IsRelevant(entity, viewer))
                expected.insert(entity.Id);
        mismatched += (fromGrid == expected && fromGrid.size() == relevant.size()) ? 0 : 1;
        total += relevant.size();
        smallest = std::min(smallest, relevant.size());
        largest = std::max(largest, relevant.size());
    }
    CHECK(mismatched == 0, "64 clients x 20000 entities: grid matches reference ({} to {} per client, {} mismatches)",
          smallest, largest, mismatched);
    double queryStart = NetNow();
    for (int repeat = 0; repeat < 10; ++repeat)
        for (const RelevancyViewer& viewer : viewers)
            grid.Query(viewer, relevant);
    const double perSnapshot = (NetNow() - queryStart) / 10.0;
    CHECK(total > 0, "64 client queries take {:.2f} ms per snapshot", perSnapshot * 1000.0);

    std::vector<RelevancyEntity> two(2);
    two[0] = { 1, { 0.0, 0.0, 1000.0 }, 5000.0, InvalidClientId, 0, 1.0f, false, false };
    two[1] = { 2, { 0.0, 0.0, 2000.0 }, 5000.0, InvalidClientId, 11, 1.0f, false, false };
    std::unordered_set<uint64_t> clientLevels{ 11 };
    RelevancyViewer walker{ 1, { { 0.0, 0.0, 0.0 } }, &clientLevels };
    ClientRelevancy history;
    RelevancyGrid small;
    small.Build(two, streamed, 5000.0);
    std::vector<RelevantEntity> now;
    history.Update(small, walker, 0.0, 5.0, now);
    const bool bothAtFirst = now.size() == 2;
    walker.Positions[0] = { 0.0, 0.0, 100000.0 };
    history.Update(small, walker, 1.0, 5.0, now);
    const bool keptWhileTimingOut = now.size() == 2;
    clientLevels.clear();
    history.Update(small, walker, 2.0, 5.0, now);
    const bool levelLeftAtOnce = now.size() == 1 && two[now[0].Index].Id == 1;
    history.Update(small, walker, 6.5, 5.0, now);
    const bool goneAfterTimeout = now.empty();
    CHECK(bothAtFirst && keptWhileTimingOut && levelLeftAtOnce && goneAfterTimeout,
          "out of range kept for 5 s timeout, level unload leaves immediately");
}

static void DeliverAck(SnapshotSender& sender, const std::vector<uint8_t>& bytes)
{
    NetReader reader(bytes);
    reader.ReadU8();
    uint32_t newest = 0, bits = 0;
    if (ReadSnapshotAck(reader, newest, bits))
        sender.Acknowledge(newest, bits);
}

struct LossyLink
{
    struct Packet { int DeliverAt; std::vector<uint8_t> Bytes; };
    std::vector<Packet> InFlight;
    void Send(std::mt19937& random, int tick, std::span<const uint8_t> bytes, float loss, int latency, int jitter)
    {
        if (std::uniform_real_distribution<float>(0.0f, 1.0f)(random) < loss)
            return;
        InFlight.push_back({ tick + latency + (jitter > 0 ? static_cast<int>(random() % (jitter + 1)) : 0), { bytes.begin(), bytes.end() } });
    }
    template<typename F> void Deliver(int tick, F&& receive)
    {
        std::stable_sort(InFlight.begin(), InFlight.end(), [](const Packet& a, const Packet& b) { return a.DeliverAt < b.DeliverAt; });
        while (!InFlight.empty() && InFlight.front().DeliverAt <= tick)
        {
            receive(InFlight.front().Bytes);
            InFlight.erase(InFlight.begin());
        }
    }
};

static void TestBudget()
{
    std::printf("\n== bandwidth budget: 3000 entities, 1.5 KB budget, 10 %% loss\n");
    std::mt19937 random(4242);
    WorldState world;
    std::unordered_map<NetId, float> priorities;
    for (NetId id = 1; id <= 3000; ++id)
    {
        auto state = std::make_shared<EntityState>();
        state->Properties = { std::vector<uint8_t>(8, 0), std::vector<uint8_t>(4, 0) };
        world.Entities[id] = state;
        priorities[id] = id <= 300 ? 4.0f : 1.0f;
    }
    SnapshotSender sender;
    SnapshotReceiver receiver;
    LossyLink toClient, toServer;
    WorldState clientWorld;
    const size_t budget = 1500;
    size_t overBudget = 0, deferredTotal = 0, snapshots = 0;
    std::unordered_map<NetId, int> lastUpdate;
    std::unordered_map<NetId, EntityStatePtr> lastHeld;
    int worstGap[2] = { 0, 0 };
    double updates[2] = { 0.0, 0.0 };
    const int changingTicks = 600, totalTicks = 800;
    for (int tick = 1; tick <= totalTicks; ++tick)
    {
        world.Tick = static_cast<uint64_t>(tick);
        if (tick <= changingTicks)
        {
            for (auto& [id, state] : world.Entities)
            {
                if (random() % 3 != 0)
                    continue;
                auto moved = std::make_shared<EntityState>(*state);
                moved->Properties[0][0] = static_cast<uint8_t>(moved->Properties[0][0] + 1);
                moved->Properties[0][1] = static_cast<uint8_t>(random());
                state = moved;
            }
        }
        NetWriter out;
        SnapshotLimits limits;
        limits.MaxBytes = budget;
        limits.Priorities = &priorities;
        SnapshotWriteStats stats;
        sender.Write(world, out, limits, &stats);
        ++snapshots;
        deferredTotal += stats.Deferred;
        overBudget += out.GetSize() > budget ? 1 : 0;
        toClient.Send(random, tick, out.GetData(), tick <= changingTicks ? 0.1f : 0.0f, 3, 2);
        toClient.Deliver(tick, [&](const std::vector<uint8_t>& bytes)
        {
            NetReader reader(bytes);
            reader.ReadU8();
            WorldState decoded;
            uint32_t sequence = 0;
            if (receiver.Read(reader, decoded, sequence) == SnapshotReceiver::Result::Applied)
            {
                clientWorld = std::move(decoded);
                NetWriter ack;
                receiver.WriteAck(ack);
                toServer.Send(random, tick, ack.GetData(), tick <= changingTicks ? 0.1f : 0.0f, 3, 2);
            }
        });
        toServer.Deliver(tick, [&](const std::vector<uint8_t>& bytes) { DeliverAck(sender, bytes); });

        if (tick > 60 && tick <= changingTicks)
        {
            for (const auto& [id, state] : world.Entities)
            {
                const int group = priorities[id] > 1.0f ? 0 : 1;
                auto held = clientWorld.Entities.find(id);
                const EntityStatePtr now = held != clientWorld.Entities.end() ? held->second : nullptr;
                auto [last, first] = lastUpdate.try_emplace(id, tick);
                if (now != lastHeld[id])
                {
                    lastHeld[id] = now;
                    last->second = tick;
                    updates[group] += first ? 0.0 : 1.0;
                }
                else if (!(now && *now == *state))
                    worstGap[group] = std::max(worstGap[group], tick - last->second);
            }
        }
    }
    bool converged = clientWorld.Entities.size() == world.Entities.size();
    for (const auto& [id, state] : world.Entities)
    {
        auto found = clientWorld.Entities.find(id);
        converged = converged && found != clientWorld.Entities.end() && *found->second == *state;
    }
    CHECK(overBudget == 0, "{} snapshots, none over {} bytes ({} deferred)", snapshots, budget, deferredTotal);
    const double seconds = (changingTicks - 60) / 30.0;
    const double rateImportant = updates[0] / 300.0 / seconds, rateOthers = updates[1] / 2700.0 / seconds;
    CHECK(worstGap[1] < 150 && rateImportant > 2.0 * rateOthers,
          "no starvation: worst wait {} (prio 4: {}); updates/s: {:.2f} vs {:.2f}",
          worstGap[1], worstGap[0], rateImportant, rateOthers);
    CHECK(converged, "converged once world stops changing");
}

static void TestManyClients()
{
    std::printf("\n== 64 clients in a 4 km world: relevancy + budget, 5 %% loss\n");
    std::mt19937 random(99);
    auto uniform = [&](double a, double b) { return std::uniform_real_distribution<double>(a, b)(random); };
    constexpr size_t Clients = 64, Others = 10000;
    std::vector<RelevancyEntity> entities;
    WorldState world;
    std::vector<glm::dvec3> velocity;
    auto encode = [](const glm::dvec3& position) { std::vector<uint8_t> bytes(24); std::memcpy(bytes.data(), &position, 24); return bytes; };
    for (size_t index = 0; index < Clients + Others; ++index)
    {
        RelevancyEntity entity;
        entity.Id = 1 + index;
        entity.Position = { uniform(-200000.0, 200000.0), 0.0, uniform(-200000.0, 200000.0) };
        entity.CullDistance = 15000.0;
        entity.Owner = index < Clients ? static_cast<ClientId>(index + 1) : InvalidClientId;
        entity.AlwaysRelevant = index == Clients;
        entities.push_back(entity);
        velocity.push_back(index < Clients || index % 5 == 0 ? glm::dvec3(uniform(-500.0, 500.0), 0.0, uniform(-500.0, 500.0)) : glm::dvec3(0.0));
    }
    for (size_t client = 0; client < Clients; ++client)
        entities[client].Position = entities[Clients + 1 + (client / 8) * 100].Position + glm::dvec3(uniform(-3000.0, 3000.0), 0.0, uniform(-3000.0, 3000.0));

    struct Client
    {
        SnapshotSender Sender;
        SnapshotReceiver Receiver;
        ClientRelevancy Relevancy;
        LossyLink ToClient, ToServer;
        WorldState Held;
        WorldState Expected;
        size_t MaxBytes = 0, TotalBytes = 0, MaxRelevant = 0;
    };
    std::vector<Client> clients(Clients);
    const std::unordered_set<uint64_t> noStreamed;
    RelevancyGrid grid;
    const size_t budget = 100000 / 30;
    const int movingTicks = 450, totalTicks = 750;
    double worstFrame = 0.0;
    std::vector<RelevantEntity> relevant;
    std::unordered_map<NetId, float> priorities;
    for (int tick = 1; tick <= totalTicks; ++tick)
    {
        const bool moving = tick <= movingTicks;
        world.Tick = static_cast<uint64_t>(tick);
        for (size_t index = 0; index < entities.size(); ++index)
        {
            if (moving)
                entities[index].Position += velocity[index] / 30.0;
            auto found = world.Entities.find(entities[index].Id);
            std::vector<uint8_t> bytes = encode(entities[index].Position);
            if (found == world.Entities.end() || found->second->Properties[0] != bytes)
            {
                auto state = std::make_shared<EntityState>();
                state->Owner = entities[index].Owner;
                state->Properties = { std::move(bytes) };
                world.Entities[entities[index].Id] = state;
            }
        }
        const double frameStart = NetNow();
        grid.Build(entities, noStreamed, 5000.0);
        for (size_t c = 0; c < Clients; ++c)
        {
            Client& client = clients[c];
            RelevancyViewer viewer{ static_cast<ClientId>(c + 1), { entities[c].Position }, nullptr };
            client.Relevancy.Update(grid, viewer, tick / 30.0, 5.0, relevant);
            FilterWorld(world, grid, relevant, client.Expected, priorities);
            client.MaxRelevant = std::max(client.MaxRelevant, client.Expected.Entities.size());
            NetWriter out;
            SnapshotLimits limits;
            limits.MaxBytes = budget;
            limits.Priorities = &priorities;
            client.Sender.Write(client.Expected, out, limits);
            client.MaxBytes = std::max(client.MaxBytes, out.GetSize());
            client.TotalBytes += out.GetSize();
            client.ToClient.Send(random, tick, out.GetData(), moving ? 0.05f : 0.0f, 2, 2);
        }
        worstFrame = std::max(worstFrame, NetNow() - frameStart);
        for (Client& client : clients)
        {
            client.ToClient.Deliver(tick, [&](const std::vector<uint8_t>& bytes)
            {
                NetReader reader(bytes);
                reader.ReadU8();
                WorldState decoded;
                uint32_t sequence = 0;
                if (client.Receiver.Read(reader, decoded, sequence) == SnapshotReceiver::Result::Applied)
                {
                    client.Held = std::move(decoded);
                    NetWriter ack;
                    client.Receiver.WriteAck(ack);
                    client.ToServer.Send(random, tick, ack.GetData(), moving ? 0.05f : 0.0f, 2, 2);
                }
            });
            client.ToServer.Deliver(tick, [&](const std::vector<uint8_t>& bytes) { DeliverAck(client.Sender, bytes); });
        }
    }
    size_t maxBytes = 0, maxRelevant = 0, converged = 0, seeOthers = 0;
    double meanRate = 0.0;
    for (size_t c = 0; c < Clients; ++c)
    {
        const Client& client = clients[c];
        maxBytes = std::max(maxBytes, client.MaxBytes);
        maxRelevant = std::max(maxRelevant, client.MaxRelevant);
        meanRate += client.TotalBytes / (totalTicks / 30.0) / Clients;
        bool same = client.Held.Entities.size() == client.Expected.Entities.size();
        for (const auto& [id, state] : client.Expected.Entities)
        {
            auto found = client.Held.Entities.find(id);
            same = same && found != client.Held.Entities.end() && *found->second == *state;
        }
        converged += same ? 1 : 0;
        for (size_t other = 0; other < Clients; ++other)
            if (other != c && client.Held.Entities.contains(entities[other].Id))
            {
                ++seeOthers;
                break;
            }
    }
    CHECK(maxBytes <= budget, "every client within {} bytes (largest {}; mean {:.1f} KB/s)", budget, maxBytes, meanRate / 1024.0);
    CHECK(maxRelevant < (Clients + Others) / 10, "a client gets at most {} of {} entities", maxRelevant, Clients + Others);
    CHECK(converged == Clients && seeOthers > Clients / 2, "all {} clients converged; {} see another player", converged, seeOthers);
    CHECK(worstFrame < 0.5, "64-client relevancy + snapshots worst {:.1f} ms", worstFrame * 1000.0);
}

static bool InsideShape(const glm::dvec3& point, const HitShape& shape)
{
    const glm::dvec3 local = glm::conjugate(glm::dquat(shape.Rotation)) * (point - shape.Center);
    switch (shape.Kind)
    {
    case HitShape::Type::Sphere: return glm::length(local) <= shape.Radius;
    case HitShape::Type::Box: return std::abs(local.x) <= shape.HalfExtents.x && std::abs(local.y) <= shape.HalfExtents.y && std::abs(local.z) <= shape.HalfExtents.z;
    case HitShape::Type::Capsule:
    {
        const double y = std::clamp(local.y, -static_cast<double>(shape.HalfHeight), static_cast<double>(shape.HalfHeight));
        return glm::length(local - glm::dvec3(0.0, y, 0.0)) <= shape.Radius;
    }
    }
    return false;
}

static void TestLagCompensation()
{
    std::printf("\n== lag compensation: hitboxes and rewound raycast\n");
    std::mt19937 random(5);
    auto uniform = [&](double a, double b) { return std::uniform_real_distribution<double>(a, b)(random); };
    size_t disagreements = 0, hits = 0, rays = 0;
    double worstDistance = 0.0;
    for (int shapeKind = 0; shapeKind < 3; ++shapeKind)
    {
        for (int ray = 0; ray < 1500; ++ray)
        {
            HitShape shape;
            shape.Kind = static_cast<HitShape::Type>(shapeKind);
            shape.Center = { uniform(-50, 50), uniform(-50, 50), uniform(-50, 50) };
            shape.Rotation = glm::normalize(glm::quat(static_cast<float>(uniform(-1, 1)), static_cast<float>(uniform(-1, 1)),
                                                      static_cast<float>(uniform(-1, 1)), static_cast<float>(uniform(-1, 1))));
            shape.HalfExtents = { static_cast<float>(uniform(5, 40)), static_cast<float>(uniform(5, 40)), static_cast<float>(uniform(5, 40)) };
            shape.Radius = static_cast<float>(uniform(5, 30));
            shape.HalfHeight = static_cast<float>(uniform(5, 40));
            const glm::dvec3 origin(uniform(-300, 300), uniform(-300, 300), uniform(-300, 300));
            if (InsideShape(origin, shape))
                continue;
            const glm::dvec3 toward = shape.Center + glm::dvec3(uniform(-40, 40), uniform(-40, 40), uniform(-40, 40)) - origin;
            const glm::dvec3 direction = glm::normalize(toward);
            double analytic = 0.0;
            glm::vec3 normal;
            const bool hit = RayHitShape(origin, direction, 1000.0, shape, analytic, normal);
            double marched = -1.0;
            for (double t = 0.0; t <= 1000.0; t += 0.25)
                if (InsideShape(origin + direction * t, shape)) { marched = t; break; }
            ++rays;
            if (hit != (marched >= 0.0))
            {
                ++disagreements;
                continue;
            }
            if (hit)
            {
                ++hits;
                worstDistance = std::max(worstDistance, std::abs(analytic - marched));
            }
        }
    }
    CHECK(disagreements * 200 < rays && worstDistance <= 0.3,
          "boxes, spheres, capsules: {} rays ({} hits) agree with ray march ({} grazing), worst dist {:.2f}",
          rays, hits, disagreements, worstDistance);

    LagCompensationHistory history;
    auto targetAt = [](double tick) { return glm::dvec3(-3000.0 + 500.0 * tick / 60.0, 100.0, 2000.0); };
    for (uint64_t tick = 1; tick <= 300; ++tick)
    {
        std::vector<Hitbox> boxes;
        Hitbox target;
        target.Entity = 77;
        target.Shape.Kind = HitShape::Type::Capsule;
        target.Shape.Center = targetAt(static_cast<double>(tick));
        target.Shape.Radius = 40.0f;
        target.Shape.HalfHeight = 50.0f;
        boxes.push_back(target);
        Hitbox shooter = target;
        shooter.Entity = 5;
        shooter.Owner = 3;
        shooter.Shape.Center = { 0.0, 100.0, 0.0 };
        boxes.push_back(shooter);
        history.Record(tick, std::move(boxes), 60.0);
    }
    const double oneWayTicks = 6.0, interpolationTicks = 5.0;
    const double serverTick = 300.0;
    const double viewTick = serverTick - oneWayTicks - interpolationTicks;
    const glm::dvec3 origin(0.0, 100.0, 0.0);
    const glm::dvec3 aim = glm::normalize(targetAt(viewTick) - origin);
    RewoundHit hit;
    const double rewound = ClampViewTick(viewTick, serverTick, oneWayTicks + interpolationTicks, 12.0, 60.0);
    const bool hitRewound = history.Raycast(rewound, origin, aim, 100000.0, 3, hit) && hit.Entity == 77;
    RewoundHit now;
    const bool hitNow = history.Raycast(serverTick, origin, aim, 100000.0, 3, now) && now.Entity == 77;
    CHECK(hitRewound && !hitNow, "rewound shot hits target ({:.0f} ticks back), un-rewound misses", serverTick - rewound);
    RewoundHit self;
    const bool skipsOwn = !history.Raycast(rewound, glm::dvec3(0.0, 100.0, -500.0), glm::dvec3(0.0, 0.0, 1.0), 1000.0, 3, self);
    const double cheat = ClampViewTick(serverTick - 50.0, serverTick, oneWayTicks + interpolationTicks, 12.0, 60.0);
    const double future = ClampViewTick(serverTick + 30.0, serverTick, oneWayTicks + interpolationTicks, 12.0, 60.0);
    CHECK(skipsOwn && cheat == serverTick - 23.0 && future == serverTick, "shooter hitbox skipped; view tick clamped properly");
}

static void TestPhysicsCorrection()
{
    std::printf("\n== physics replication: predictive interpolation\n");
    BodyCorrectionSettings settings;
    const float dt = 1.0f / 60.0f;
    auto serverAt = [](int tick)
    {
        BodyState state;
        const double t = tick / 60.0;
        if (t < 2.0) { state.Position = { 200.0 * t, 50.0, 0.0 }; state.LinearVelocity = { 200.0f, 0.0f, 0.0f }; }
        else { state.Position = { 400.0, 50.0, 100.0 * (t - 2.0) }; state.LinearVelocity = { 0.0f, 0.0f, 100.0f }; }
        state.Rotation = glm::angleAxis(static_cast<float>(t), glm::vec3(0.0f, 1.0f, 0.0f));
        state.AngularVelocity = { 0.0f, 1.0f, 0.0f };
        return state;
    };
    BodyState client = serverAt(0);
    client.Position += glm::dvec3(50.0, 0.0, 0.0);
    const int latency = 6;
    double errorAfterSecond = 0.0, worstAfterTurn = 0.0;
    for (int tick = 1; tick <= 240; ++tick)
    {
        client.Position += glm::dvec3(client.LinearVelocity) * static_cast<double>(dt);
        const BodyState target = ExtrapolateBody(serverAt(std::max(tick - latency, 0)), latency / 60.0, settings.MaxExtrapolation);
        CorrectBody(client, target, dt, settings);
        const double error = glm::distance(client.Position, serverAt(tick).Position);
        if (tick == 60)
            errorAfterSecond = error;
        if (tick > 120 + latency + 30)
            worstAfterTurn = std::max(worstAfterTurn, error);
    }
    CHECK(errorAfterSecond < 1.0 && worstAfterTurn < 1.0,
          "50 cm error gone within 1 s ({:.2f} cm); after turn within {:.2f} cm", errorAfterSecond, worstAfterTurn);
    BodyState far = client;
    far.Position += glm::dvec3(1000.0, 0.0, 0.0);
    BodyState rest;
    rest.Position = client.Position + glm::dvec3(0.3, 0.0, 0.0);
    rest.Rotation = client.Rotation;
    rest.Sleeping = true;
    BodyState settled = client;
    const bool snapped = CorrectBody(far, serverAt(240), dt, settings) == BodyCorrection::Snapped && far.Position == serverAt(240).Position;
    const bool resting = CorrectBody(settled, rest, dt, settings) == BodyCorrection::AtRest && settled.Sleeping;
    CHECK(snapped && resting, "10 m error snaps immediately; sleeping body within 1 cm stays asleep");
}

static void TestAnimationCodec()
{
    std::printf("\n== animation replication: parameters and montages\n");
    std::mt19937 random(9);
    size_t roundTrips = 0, failures = 0;
    for (int i = 0; i < 2000; ++i)
    {
        AnimationNetState state;
        for (int p = 0; p < static_cast<int>(random() % 12); ++p)
        {
            AnimParameter parameter;
            parameter.NameHash = HashParameterName("Param" + std::to_string(p));
            switch (random() % 4)
            {
            case 0: parameter.Value = (random() % 2) == 0; break;
            case 1: parameter.Value = static_cast<int32_t>(random()); break;
            case 2: parameter.Value = static_cast<float>(random() % 10000) / 7.0f; break;
            default: parameter.Value = glm::vec2(static_cast<float>(random() % 100), -static_cast<float>(random() % 100)); break;
            }
            state.Parameters.push_back(parameter);
        }
        for (int m = 0; m < static_cast<int>(random() % 3); ++m)
        {
            AnimMontage montage;
            montage.Slot = m == 0 ? "UpperBody" : "FullBody";
            montage.Clip = random();
            montage.Serial = random() % 1000;
            montage.StartTick = random();
            montage.Rate = 1.25f;
            montage.Stopped = (random() % 2) == 0;
            montage.StopBlendOut = montage.Stopped ? 0.4f : 0.2f;
            state.Montages.push_back(montage);
        }
        AnimationNetState decoded;
        const bool ok = DecodeAnimation(EncodeAnimation(state), decoded) && decoded == state;
        roundTrips += ok ? 1 : 0;
        failures += ok ? 0 : 1;
    }
    size_t accepted = 0;
    for (int i = 0; i < 50000; ++i)
    {
        std::vector<uint8_t> junk(random() % 48);
        for (uint8_t& b : junk) b = static_cast<uint8_t>(random());
        AnimationNetState decoded;
        accepted += DecodeAnimation(junk, decoded) ? 1 : 0;
    }
    CHECK(failures == 0, "{} random animation states round-trip; 50000 fuzz inputs safe ({} valid)", roundTrips, accepted);
}

// Standalone INetWorldAdapter + NetReplication + NetSession + SetParallelForCallback end-to-end test.
struct MockWorldAdapter final : INetWorldAdapter
{
    struct MockEntity
    {
        uint64_t Prefab = 1;
        ClientId Owner = InvalidClientId;
        glm::dvec3 Position{ 0.0 };
        uint32_t Health = 100;
    };

    std::unordered_map<NetEntityId, MockEntity> Entities;
    uint64_t Tick = 1;
    int RpcCount = 0;
    uint32_t LastRpcMethod = 0;
    int PredictedSteps = 0;

    void CollectReplicatedEntities(std::vector<NetEntityId>& outEntities) override
    {
        outEntities.clear();
        for (const auto& [id, _] : Entities)
            outEntities.push_back(id);
    }

    bool ReadEntityState(NetEntityId id, EntityState& outState, RelevancyEntity& outRelevancy) override
    {
        auto it = Entities.find(id);
        if (it == Entities.end())
            return false;
        const MockEntity& e = it->second;
        outState.Prefab = e.Prefab;
        outState.Owner = e.Owner;
        outState.Properties.clear();
        outState.Properties.push_back(EncodePosition(e.Position, 0.01));
        NetWriter hp(4);
        hp.WriteU32(e.Health);
        outState.Properties.push_back({ hp.GetData().begin(), hp.GetData().end() });

        outRelevancy.Id = id;
        outRelevancy.Position = e.Position;
        outRelevancy.CullDistance = 10000.0;
        outRelevancy.Owner = e.Owner;
        outRelevancy.AlwaysRelevant = true;
        return true;
    }

    NetEntityId OnClientSpawnEntity(NetEntityId serverId, uint64_t prefabId, const glm::dvec3& pos, ClientId owner) override
    {
        MockEntity& e = Entities[serverId];
        e.Prefab = prefabId;
        e.Position = pos;
        e.Owner = owner;
        return serverId;
    }

    void OnClientDestroyEntity(NetEntityId id) override
    {
        Entities.erase(id);
    }

    void ApplyEntityState(NetEntityId id, const EntityState& state, const EntityState*) override
    {
        MockEntity& e = Entities[id];
        e.Owner = state.Owner;
        if (!state.Properties.empty())
            DecodePosition(state.Properties[0], 0.01, e.Position);
        if (state.Properties.size() > 1)
        {
            NetReader r(state.Properties[1]);
            e.Health = r.ReadU32();
        }
    }

    void StepPredictedEntity(NetEntityId id, const InputFrame& input, float dt) override
    {
        ++PredictedSteps;
        if (auto it = Entities.find(id); it != Entities.end())
            it->second.Position += glm::dvec3(input.Move) * static_cast<double>(dt);
    }

    void OnDeliverRpc(NetEntityId, uint8_t, uint32_t methodId, std::span<const uint8_t>) override
    {
        ++RpcCount;
        LastRpcMethod = methodId;
    }

    uint64_t GetCurrentTick() const override { return Tick; }
};

static void TestWorldAdapterReplication()
{
    std::printf("\n== INetWorldAdapter + NetReplication + NetSession + ParallelForCallback (loopback)\n");

    std::atomic<uint32_t> parallelInvocations{ 0 };
    SetParallelForCallback([&](uint32_t count, const std::function<void(uint32_t)>& body)
    {
        parallelInvocations.fetch_add(1, std::memory_order_relaxed);
        for (uint32_t i = 0; i < count; ++i)
            body(i);
    });

    MockWorldAdapter serverWorld;
    serverWorld.Entities[100] = { 0x42, 1, glm::dvec3(10.0, 20.0, 30.0), 85 };

    MockWorldAdapter clientWorld;
    MockWorldAdapter clientWorld2;

    NetSessionConfig serverCfg;
    serverCfg.Compatibility = Game();
    serverCfg.ServerName = "AdapterServer";
    serverCfg.SnapshotRate = 60.0f;
    NetSession serverSession(serverCfg);
    serverSession.SetWorldAdapter(&serverWorld);
    serverSession.FillWelcome = [](NetWelcome& w) { w.SceneHandle = 12345; w.ServerTick = 1; };
    CHECK(serverSession.Host(7290, true, true), "NetSession::Host on loopback:7290 ({})", serverSession.Status());

    NetSessionConfig clientCfg;
    clientCfg.Compatibility = Game();
    NetSession clientSession(clientCfg);
    clientSession.SetWorldAdapter(&clientWorld);
    bool joinedScene = false;
    clientSession.OnJoined = [&](uint64_t sceneHandle) { joinedScene = (sceneHandle == 12345); return true; };
    CHECK(clientSession.Join("loopback:7290", "Bob"), "NetSession::Join loopback:7290 (Bob)");

    NetSession clientSession2(clientCfg);
    clientSession2.SetWorldAdapter(&clientWorld2);
    bool joinedScene2 = false;
    clientSession2.OnJoined = [&](uint64_t sceneHandle) { joinedScene2 = (sceneHandle == 12345); return true; };
    CHECK(clientSession2.Join("loopback:7290", "Carol"), "NetSession::Join loopback:7290 (Carol)");

    auto pumpSessions = [&](double seconds, const std::function<bool()>& done)
    {
        const double until = NetNow() + seconds;
        while (NetNow() < until)
        {
            serverWorld.Tick++;
            serverSession.Receive(1.0f / 60.0f);
            clientSession.Receive(1.0f / 60.0f);
            clientSession2.Receive(1.0f / 60.0f);
            if (auto* rep = serverSession.GetReplication())
                rep->ProcessServerInputs(1.0f / 60.0f);
            serverSession.AfterScene(1.0f / 60.0f);
            clientSession.AfterScene(1.0f / 60.0f);
            clientSession2.AfterScene(1.0f / 60.0f);
            serverSession.Send();
            clientSession.Send();
            clientSession2.Send();
            if (done && done())
                return true;
            std::this_thread::sleep_for(std::chrono::milliseconds(1));
        }
        return done ? done() : true;
    };

    pumpSessions(3.0, [&] { return joinedScene && joinedScene2 && clientWorld.Entities.contains(100) && clientWorld2.Entities.contains(100); });
    CHECK(joinedScene && joinedScene2 && clientWorld.Entities.contains(100) && clientWorld2.Entities.contains(100),
          "both clients joined and received entity 100 via INetWorldAdapter");
    CHECK(clientWorld.Entities[100].Health == 85 && glm::distance(clientWorld.Entities[100].Position, glm::dvec3(10.0, 20.0, 30.0)) < 0.05,
          "replicated entity 100 matches server state (health {}, parallel calls {})", clientWorld.Entities[100].Health, parallelInvocations.load());
    CHECK(parallelInvocations.load() > 0, "SetParallelForCallback was invoked during multi-client snapshot broadcast");

    // Test RPC server -> client and predicted input client -> server.
    const std::vector<uint8_t> rpcArgs = { 1, 2, 3, 4 };
    serverSession.GetReplication()->SendRpc(100, 0, RpcKind::Multicast, 0x777, true, rpcArgs);
    InputFrame input;
    input.Sequence = 1;
    input.Move = glm::vec3(60.0f, 0.0f, 0.0f);
    const ClientId entityOwner = serverWorld.Entities[100].Owner;
    NetSession& ownerSession = (clientSession.GetClient()->GetWelcome().Client == entityOwner) ? clientSession : clientSession2;
    ownerSession.GetReplication()->SubmitInput(100, input);

    pumpSessions(3.0, [&] { return clientWorld.RpcCount == 1 && clientWorld2.RpcCount == 1 && serverWorld.PredictedSteps == 1; });
    CHECK(clientWorld.RpcCount == 1 && clientWorld2.RpcCount == 1 && clientWorld.LastRpcMethod == 0x777,
          "Multicast RPC delivered to both clients via INetWorldAdapter::OnDeliverRpc");
    CHECK(serverWorld.PredictedSteps == 1 && serverWorld.Entities[100].Position.x > 10.5,
          "Client input stepped server entity via INetWorldAdapter::StepPredictedEntity (x={:.2f})", serverWorld.Entities[100].Position.x);

    clientSession2.Leave();
    clientSession.Leave();
    serverSession.Leave();
    SetParallelForCallback(nullptr);
}

int main(int argc, char** argv)
{
    const bool offline = argc > 1 && std::strcmp(argv[1], "--offline") == 0;
    TestReaderFuzz();
    TestSnapshots();
    TestRelevancy();
    TestBudget();
    TestManyClients();
    TestLagCompensation();
    TestPhysicsCorrection();
    TestAnimationCodec();
    TestQuantize();
    TestPrediction();
    TestClockAndInterpolation();
    TestWorldAdapterReplication();
    for (bool loopback : { true, false })
    {
        if (offline)
            break;
        const uint16_t base = loopback ? 7100 : 7200;
        TestHandshake(loopback, base + 0);
        TestEmulation(loopback, base + 10);
        TestRefusals(loopback, base + 20);
        TestBadClients(loopback, base + 30);
        TestTimeouts(loopback, base + 40);
        TestShutdown(loopback, base + 50);
    }
    std::printf("\n%d checks, %d failed\n", s_Checks, s_Failures);
    return s_Failures == 0 ? 0 : 1;
}
