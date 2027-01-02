// SPDX-FileCopyrightText: Copyright 2026 Lichii Emulator Project
// SPDX-License-Identifier: GPL-3.0-or-later

#include <algorithm>
#include <atomic>
#include <chrono>
#include <memory>
#include <mutex>
#include <optional>
#include <string>
#include <string_view>
#include <thread>
#include <utility>
#include <vector>

#include <catch2/catch_test_macros.hpp>

#include "network/network.h"
#include "network/packet.h"
#include "network/room.h"
#include "network/room_enet.h"
#include "network/room_member.h"

namespace {

using namespace std::chrono_literals;
using Host = std::unique_ptr<ENetHost, decltype(&enet_host_destroy)>;

template <typename Func>
bool WaitUntil(Func&& func) {
    const auto end = std::chrono::steady_clock::now() + 10s;
    while (!func()) {
        if (std::chrono::steady_clock::now() > end) {
            return false;
        }
        std::this_thread::sleep_for(5ms);
    }
    return true;
}

struct NetworkScope {
    NetworkScope() {
        REQUIRE(Network::Init());
    }
    ~NetworkScope() {
        Network::Shutdown();
    }
};

/// A host on a free port of this machine
Host LocalHost() {
    ENetAddress address{};
    REQUIRE(enet_address_set_host_ip(&address, "127.0.0.1") == 0);
    Host host{Network::CreateRoomHost(&address, 4), &enet_host_destroy};
    REQUIRE(host);
    return host;
}

void Send(ENetPeer* peer, const Network::Packet& packet) {
    ENetPacket* const enet_packet =
        enet_packet_create(packet.GetData(), packet.GetDataSize(), ENET_PACKET_FLAG_RELIABLE);
    REQUIRE(enet_packet);
    REQUIRE(enet_peer_send(peer, 0, enet_packet) == 0);
}

/// Runs the host until func holds
template <typename Func>
bool PumpUntil(ENetHost* host, Func&& func) {
    const auto end = std::chrono::steady_clock::now() + 10s;
    while (!func()) {
        if (std::chrono::steady_clock::now() > end) {
            return false;
        }
        ENetEvent event{};
        if (enet_host_service(host, &event, 5) > 0 && event.type == ENET_EVENT_TYPE_RECEIVE) {
            enet_packet_destroy(event.packet);
        }
    }
    return true;
}

Network::Packet JoinRequest(const std::string& nickname, const std::string& password = "",
                            u32 version = Network::network_version) {
    Network::Packet packet;
    packet.Write(static_cast<u8>(Network::IdJoinRequest));
    packet.Write(nickname);
    packet.Write(Network::NoPreferredIP);
    packet.Write(version);
    packet.Write(password);
    packet.Write(std::string{});
    return packet;
}

ENetPeer* Connect(ENetHost* client, u16 port) {
    ENetAddress address{};
    REQUIRE(enet_address_set_host_ip(&address, "127.0.0.1") == 0);
    address.port = port;
    auto* peer = enet_host_connect(client, &address, Network::RoomChannelCount, 0);
    REQUIRE(peer);
    REQUIRE(PumpUntil(client, [&] { return peer->state == ENET_PEER_STATE_CONNECTED; }));
    return peer;
}

u8 NextMessage(ENetHost* client) {
    const auto end = std::chrono::steady_clock::now() + 3s;
    while (std::chrono::steady_clock::now() < end) {
        ENetEvent event{};
        if (enet_host_service(client, &event, 5) > 0 && event.type == ENET_EVENT_TYPE_RECEIVE) {
            const u8 id = event.packet->dataLength ? event.packet->data[0] : 0;
            enet_packet_destroy(event.packet);
            return id;
        }
    }
    return 0;
}

Network::Packet ChatFromRoom(const std::string& message) {
    Network::Packet packet;
    packet.Write(static_cast<u8>(Network::IdChatMessage));
    packet.Write(std::string{"sender"});
    packet.Write(std::string{});
    packet.Write(message);
    return packet;
}

/// A room on a free port of this machine
struct LocalRoom {
    explicit LocalRoom(const std::string& password = "", u32 slots = 4) {
        port = LocalHost()->address.port;
        REQUIRE(
            room->Create("room", "", "127.0.0.1", port, password, slots, "host", {}, nullptr, {}));
    }

    std::vector<std::string> Nicknames() const {
        std::vector<std::string> names;
        for (const auto& member : room->GetRoomMemberList()) {
            names.push_back(member.nickname);
        }
        return names;
    }

    NetworkScope network;
    std::shared_ptr<Network::Room> room{Network::GetRoom().lock()};
    u16 port{};
};

/// A client that sends what it is told to
struct Client {
    explicit Client(u16 port) {
        REQUIRE(host);
        ENetAddress address{};
        REQUIRE(enet_address_set_host_ip(&address, "127.0.0.1") == 0);
        address.port = port;
        peer = enet_host_connect(host.get(), &address, Network::RoomChannelCount, 0);
        REQUIRE(peer);
        REQUIRE(WaitFor([&] { return peer->state == ENET_PEER_STATE_CONNECTED; }));
        // The room does not know that it is connected until it has the last message
        enet_host_flush(host.get());
    }

    template <typename Func>
    bool WaitFor(Func&& func, std::chrono::milliseconds limit = 10s) {
        const auto end = std::chrono::steady_clock::now() + limit;
        while (!func()) {
            if (std::chrono::steady_clock::now() > end) {
                return false;
            }
            ENetEvent event{};
            if (enet_host_service(host.get(), &event, 5) <= 0) {
                continue;
            }
            if (event.type == ENET_EVENT_TYPE_DISCONNECT) {
                disconnected = true;
            } else if (event.type == ENET_EVENT_TYPE_RECEIVE) {
                if (event.packet->dataLength != 0) {
                    messages.push_back(event.packet->data[0]);
                }
                enet_packet_destroy(event.packet);
            }
        }
        return true;
    }

    /// Waits until the room has the packet, and some more for what it does with it
    void SendAndSettle(const Network::Packet& packet) {
        Send(peer, packet);
        CHECK(WaitFor([&] { return enet_peer_has_outgoing_commands(peer) == 0; }));
        WaitFor([] { return false; }, 200ms);
    }

    bool Got(u8 message) const {
        return std::ranges::find(messages, message) != messages.end();
    }

    Host host{Network::CreateRoomHost(nullptr, 1), &enet_host_destroy};
    ENetPeer* peer{};
    std::vector<u8> messages; ///< The ids of the packets it received
    bool disconnected{};
};

constexpr Network::IPv4Address OtherAddress{192, 168, 200, 200};

Network::Packet LdnPacket(const Network::IPv4Address& source,
                          const Network::IPv4Address& destination, bool broadcast) {
    Network::Packet packet;
    packet.Write(static_cast<u8>(Network::IdLdnPacket));
    packet.Write(static_cast<u8>(Network::LDNPacketType::Disconnect));
    packet.Write(source);
    packet.Write(destination);
    packet.Write(broadcast);
    packet.Write(std::vector<u8>{1, 2, 3});
    return packet;
}

Network::Packet ProxyPacket(const Network::IPv4Address& source,
                            const Network::IPv4Address& destination, bool broadcast) {
    Network::Packet packet;
    packet.Write(static_cast<u8>(Network::IdProxyPacket));
    packet.Write(static_cast<u8>(Network::Domain::INET));
    packet.Write(source);
    packet.Write(u16{1000});
    packet.Write(static_cast<u8>(Network::Domain::INET));
    packet.Write(destination);
    packet.Write(u16{2000});
    packet.Write(static_cast<u8>(Network::Protocol::UDP));
    packet.Write(broadcast);
    packet.Write(std::vector<u8>{4, 5, 6});
    return packet;
}

/// What LdnPacket and ProxyPacket have after the header: a size and three bytes
constexpr std::size_t DataSize = sizeof(u32) + 3;

/// The first bytes of a packet
Network::Packet Cut(const Network::Packet& packet, std::size_t size) {
    Network::Packet cut;
    cut.Append(packet.GetData(), size);
    return cut;
}

Network::Packet GameInfo(const std::string& name) {
    Network::Packet packet;
    packet.Write(static_cast<u8>(Network::IdSetGameInfo));
    packet.Write(name);
    packet.Write(u64{1});
    packet.Write(std::string{"1.0"});
    return packet;
}

Network::Packet Moderation(Network::RoomMessageTypes type, const std::string& nickname) {
    Network::Packet packet;
    packet.Write(static_cast<u8>(type));
    packet.Write(nickname);
    return packet;
}

/// The member of this process, and what it receives
struct Player {
    explicit Player(const LocalRoom& room, const std::string& password = "",
                    const std::string& nickname = "player") {
        member->Join(nickname, "127.0.0.1", room.port, 0, Network::NoPreferredIP, password, "");
        REQUIRE(WaitUntil([&] {
            const auto state = member->GetState();
            return state == Network::RoomMember::State::Joined ||
                   state == Network::RoomMember::State::Moderator;
        }));
    }
    ~Player() {
        member->Leave();
        member->Unbind(proxy_handle);
        member->Unbind(ldn_handle);
    }

    std::vector<Network::ProxyPacket> Proxy() {
        std::scoped_lock lock{mutex};
        return proxy;
    }
    std::vector<Network::LDNPacket> Ldn() {
        std::scoped_lock lock{mutex};
        return ldn;
    }

    std::shared_ptr<Network::RoomMember> member{Network::GetRoomMember().lock()};
    std::mutex mutex; ///< Of proxy and ldn, which the thread of the member fills
    std::vector<Network::ProxyPacket> proxy;
    std::vector<Network::LDNPacket> ldn;
    Network::RoomMember::CallbackHandle<Network::ProxyPacket> proxy_handle{
        member->BindOnProxyPacketReceived([this](const Network::ProxyPacket& packet) {
            std::scoped_lock lock{mutex};
            proxy.push_back(packet);
        })};
    Network::RoomMember::CallbackHandle<Network::LDNPacket> ldn_handle{
        member->BindOnLdnPacketReceived([this](const Network::LDNPacket& packet) {
            std::scoped_lock lock{mutex};
            ldn.push_back(packet);
        })};
};

} // Anonymous namespace

TEST_CASE("Lobby identities last one admission and only peers playing the lobby game are friends",
          "[network][room]") {
    const NetworkScope network;
    const u16 port = LocalHost()->address.port;
    const auto room = Network::GetRoom().lock();
    const auto host = Network::GetRoomMember().lock();
    Network::RoomMember guest;
    const Network::GameInfo game{"Fixture", 123, "1"};
    REQUIRE(room->Create("room", "", "127.0.0.1", port, "", 2, "Host", game));
    host->Join("Host", "127.0.0.1", port);
    REQUIRE(WaitUntil([&] { return host->GetState() == Network::RoomMember::State::Moderator; }));
    host->SendGameInfo(game);
    guest.Join("Guest", "127.0.0.1", port);
    guest.SendGameInfo({"Other", 456, "1"});
    REQUIRE(WaitUntil([&] {
        const auto members = host->GetMemberInformationSnapshot();
        return members.size() == 2 && members.back().game_info.id == 456;
    }));
    REQUIRE(Network::GetLobbyRoster(game.id));
    CHECK(Network::GetLobbyRoster(game.id)->peers.empty());
    guest.SendGameInfo(game);
    const auto playing = [&] {
        const auto a = host->GetLobbyRoster(game.id);
        const auto b = guest.GetLobbyRoster(game.id);
        return a && b && a->peers.size() == 1 && b->peers.size() == 1;
    };
    REQUIRE(WaitUntil(playing));
    host->SetLobbyNames({{"Guest", "River (2)"}});
    const auto a = *host->GetLobbyRoster(game.id);
    const auto b = *guest.GetLobbyRoster(game.id);
    CHECK(a.self.id != 0);
    CHECK(b.self.id != 0);
    CHECK(a.self.id != b.self.id);
    CHECK(a.self.id == b.peers.front().id);
    CHECK(b.self.id == a.peers.front().id);
    CHECK(a.peers.front().name == "River (2)");
    CHECK(b.peers.front().name == "Host");
    CHECK(a.peers.front().ip == b.self.ip);
    CHECK(host->GetLobbyRoster(456)->peers.empty());

    guest.Leave();
    CHECK_FALSE(guest.GetLobbyRoster(game.id));
    REQUIRE(WaitUntil([&] { return host->GetLobbyRoster(game.id)->peers.empty(); }));
    guest.Join("Guest", "127.0.0.1", port);
    REQUIRE(WaitUntil(playing));
    CHECK(guest.GetLobbyRoster(game.id)->self.id != b.self.id);
    CHECK(host->GetLobbyRoster(game.id)->self.id == a.self.id);
    SECTION("kick") {
        host->SendModerationRequest(Network::IdModKick, "Guest");
    }
    SECTION("ban") {
        host->SendModerationRequest(Network::IdModBan, "Guest");
    }
    SECTION("room closed") {
        room->Destroy();
        REQUIRE(WaitUntil([&] { return !Network::GetLobbyRoster(game.id); }));
    }
    REQUIRE(WaitUntil([&] { return !guest.GetLobbyRoster(game.id); }));
    const auto roster = Network::GetLobbyRoster(game.id);
    CHECK((!roster || roster->peers.empty()));
    guest.Leave();
    host->Leave();
}

TEST_CASE("A policy lobby revokes friendship when its guest loses admission", "[network][room]") {
    std::atomic<bool> admitted{true};
    const NetworkScope network;
    const u16 port = LocalHost()->address.port;
    const auto room = Network::GetRoom().lock();
    const auto host = Network::GetRoomMember().lock();
    const Network::GameInfo game{"Fixture", 123, "1"};
    const Network::Room::MembershipPolicy policy{
        "Host", [&](u16, std::string_view nickname) -> std::optional<std::string> {
            if (admitted && nickname == "Guest")
                return "private membership";
            return std::nullopt;
        }};
    REQUIRE(room->Create("room", "", "127.0.0.1", port, "", 2, "", game, nullptr, {}, policy));
    Network::RoomMember guest;
    host->Join("Host", "127.0.0.1", port);
    REQUIRE(WaitUntil([&] { return host->GetState() == Network::RoomMember::State::Joined; }));
    host->SendGameInfo(game);
    guest.Join("Guest", "127.0.0.1", port);
    guest.SendGameInfo(game);
    CHECK(WaitUntil([&] {
        const auto roster = Network::GetLobbyRoster(game.id);
        return roster && roster->peers.size() == 1;
    }));
    admitted = false;
    CHECK(WaitUntil([&] {
        const auto roster = Network::GetLobbyRoster(game.id);
        return roster && roster->peers.empty() && !guest.GetLobbyRoster(game.id);
    }));
    guest.Leave();
    host->Leave();
}

TEST_CASE("Ordinary rooms still accept more than eight members", "[network][room]") {
    const NetworkScope network;
    const u16 port = LocalHost()->address.port;
    const auto room = Network::GetRoom().lock();
    REQUIRE(room->Create("room", "", "127.0.0.1", port, "", 16));
    std::vector<Host> clients;
    for (int i = 0; i < 12; ++i) {
        auto& client = clients.emplace_back(LocalHost());
        auto* peer = Connect(client.get(), port);
        Send(peer, JoinRequest("Player" + std::to_string(i)));
        REQUIRE(NextMessage(client.get()) == Network::IdRoomInformation);
        REQUIRE(NextMessage(client.get()) == Network::IdJoinSuccess);
    }
    CHECK(room->GetRoomMemberList().size() == 12);
}

TEST_CASE("A policy room binds the host first and tracks each guest by port, name and ID",
          "[network][room]") {
    std::atomic<int> roster{1};
    const NetworkScope network;
    const auto host = LocalHost();
    const auto guest = LocalHost();
    const u16 port = LocalHost()->address.port;
    const auto room = Network::GetRoom().lock();
    const Network::Room::MembershipPolicy policy{
        "Host",
        [&, guest_port = guest->address.port](u16 source, std::string_view nickname)
            -> std::optional<std::string> {
            const auto id = roster.load();
            if (source != guest_port || nickname != "Guest" || id == 0) {
                return std::nullopt;
            }
            return std::to_string(id);
        },
        [](std::string_view message) { return message == "hello"; }};
    REQUIRE_FALSE(room->Create("room", "", "", port, "", 2, "Host", {}, nullptr, {}, policy));
    REQUIRE(room->Create("room", "", "127.0.0.1", port, "", 2, "Host", {}, nullptr, {}, policy));
    auto* guest_peer = Connect(guest.get(), port);
    Send(guest_peer, JoinRequest("Guest"));
    REQUIRE(NextMessage(guest.get()) == Network::IdWrongPassword);
    enet_peer_disconnect_now(guest_peer, 0);

    auto* host_peer = Connect(host.get(), port);
    Send(host_peer, JoinRequest("Host"));
    REQUIRE(NextMessage(host.get()) == Network::IdRoomInformation);
    REQUIRE(NextMessage(host.get()) == Network::IdJoinSuccess);
    const auto other = LocalHost();
    auto* other_peer = Connect(other.get(), port);
    Network::Packet scan;
    scan.Write(static_cast<u8>(Network::IdLdnPacket))
        .Write(static_cast<u8>(Network::LDNPacketType::Scan))
        .Write(room->GetRoomMemberList().front().fake_ip)
        .Write(Network::IPv4Address{})
        .Write(true)
        .Write(std::vector<u8>{});
    Send(other_peer, scan);
    Send(other_peer, JoinRequest("Guest"));
    REQUIRE(NextMessage(other.get()) == Network::IdWrongPassword);
    guest_peer = Connect(guest.get(), port);
    Send(guest_peer, JoinRequest("Other"));
    REQUIRE(NextMessage(guest.get()) == Network::IdWrongPassword);
    enet_peer_disconnect_now(guest_peer, 0);
    guest_peer = Connect(guest.get(), port);
    Send(guest_peer, JoinRequest("Guest"));
    REQUIRE(NextMessage(guest.get()) == Network::IdRoomInformation);
    REQUIRE(NextMessage(guest.get()) == Network::IdJoinSuccess);
    REQUIRE(NextMessage(host.get()) == Network::IdStatusMessage);
    REQUIRE(NextMessage(host.get()) == Network::IdRoomInformation);

    const auto members = room->GetRoomMemberList();
    REQUIRE(members.size() == 2);
    Network::Packet blocked;
    blocked.Write(static_cast<u8>(Network::IdChatMessage)).Write("not allowed");
    Send(guest_peer, blocked);
    Network::Packet accepted;
    accepted.Write(static_cast<u8>(Network::IdChatMessage)).Write("hello");
    Send(guest_peer, accepted);
    enet_host_flush(guest.get());
    REQUIRE(NextMessage(host.get()) == Network::IdChatMessage);
    Send(host_peer, scan);
    enet_host_flush(host.get());
    REQUIRE(NextMessage(guest.get()) == Network::IdLdnPacket);
    Network::Packet response;
    response.Write(static_cast<u8>(Network::IdProxyPacket))
        .Write(static_cast<u8>(Network::Domain::INET))
        .Write(members[1].fake_ip)
        .Write(u16{1234})
        .Write(static_cast<u8>(Network::Domain::INET))
        .Write(members[0].fake_ip)
        .Write(u16{1234})
        .Write(static_cast<u8>(Network::Protocol::UDP))
        .Write(false)
        .Write(std::vector<u8>{1, 2});
    Send(guest_peer, scan);
    Send(guest_peer, response);
    enet_host_flush(guest.get());
    REQUIRE(NextMessage(host.get()) == Network::IdProxyPacket);

    Network::Packet ban;
    ban.Write(static_cast<u8>(Network::IdModBan)).Write("Guest");
    Send(host_peer, ban);
    REQUIRE(NextMessage(host.get()) == Network::IdModPermissionDenied);
    CHECK(room->GetBanList().second.empty());
    REQUIRE(room->GetRoomMemberList().size() == 2);

    SECTION("the member leaves") {
        roster = 0;
    }
    SECTION("the same port and name now belong to a different member") {
        roster = 2;
    }
    REQUIRE(WaitUntil([&] { return room->GetRoomMemberList().size() == 1; }));
    CHECK(room->GetRoomMemberList().front().nickname == "Host");
}

TEST_CASE("A room ignores packets without data", "[network][room]") {
    const NetworkScope network;
    const u16 port = LocalHost()->address.port;
    const auto room = Network::GetRoom().lock();
    REQUIRE(room->Create("room", "", "127.0.0.1", port, "", 4, "host", {}, nullptr, {}));

    const Host client{Network::CreateRoomHost(nullptr, 1), &enet_host_destroy};
    REQUIRE(client);
    ENetAddress address{};
    REQUIRE(enet_address_set_host_ip(&address, "127.0.0.1") == 0);
    address.port = port;
    ENetPeer* const peer = enet_host_connect(client.get(), &address, Network::RoomChannelCount, 0);
    REQUIRE(peer);
    REQUIRE(PumpUntil(client.get(), [&] { return peer->state == ENET_PEER_STATE_CONNECTED; }));

    // The packets are reliable and in order, so the room has read the empty one when it takes the
    // next
    Send(peer, {});
    Send(peer, JoinRequest("first"));
    CHECK(PumpUntil(client.get(), [&] { return room->GetRoomMemberList().size() == 1; }));
    Send(peer, {});
    CHECK(PumpUntil(client.get(), [&] { return enet_peer_has_outgoing_commands(peer) == 0; }));

    const auto member = Network::GetRoomMember().lock();
    member->Join("second", "127.0.0.1", port, 0, Network::NoPreferredIP, "", "");
    CHECK(WaitUntil([&] { return member->GetState() == Network::RoomMember::State::Joined; }));
    CHECK(room->GetRoomMemberList().size() == 2);
    member->Leave();
}

TEST_CASE("Hosting again closes the room that is still open", "[network][room]") {
    const NetworkScope network;
    const u16 port = LocalHost()->address.port;
    const auto room = Network::GetRoom().lock();
    REQUIRE(room->Create("first", "", "127.0.0.1", port, "", 4, "host", {}, nullptr, {}));

    // The first room holds the port, so its loop has to let go of its host before this binds
    REQUIRE(room->Create("second", "", "127.0.0.1", port, "", 4, "host", {}, nullptr, {}));
    CHECK(room->GetState() == Network::Room::State::Open);

    const auto member = Network::GetRoomMember().lock();
    member->Join("player", "127.0.0.1", port, 0, Network::NoPreferredIP, "", "");
    CHECK(WaitUntil([&] { return member->GetState() == Network::RoomMember::State::Joined; }));
    CHECK(WaitUntil([&] { return member->GetRoomInformationSnapshot().name == "second"; }));
    member->Leave();

    // A room that can't be made must not leave the old loop running without a host
    const Host taken = LocalHost();
    CHECK_FALSE(room->Create("third", "", "127.0.0.1", taken->address.port, "", 4, "host", {},
                             nullptr, {}));
    CHECK(room->GetState() == Network::Room::State::Closed);
}

TEST_CASE("A room member ignores packets without data", "[network][room]") {
    const NetworkScope network;
    const Host host = LocalHost();
    std::atomic<bool> hosting{true};
    std::thread room{[&] {
        while (hosting) {
            ENetEvent event{};
            if (enet_host_service(host.get(), &event, 5) <= 0 ||
                event.type != ENET_EVENT_TYPE_RECEIVE) {
                continue;
            }
            const bool join =
                event.packet->dataLength != 0 && event.packet->data[0] == Network::IdJoinRequest;
            enet_packet_destroy(event.packet);
            if (join) {
                Network::Packet joined;
                joined.Write(static_cast<u8>(Network::IdJoinSuccess));
                joined.Write(Network::IPv4Address{192, 168, 0, 2});
                const auto send = [&](const Network::Packet& packet) {
                    enet_peer_send(event.peer, 0,
                                   enet_packet_create(packet.GetData(), packet.GetDataSize(),
                                                      ENET_PACKET_FLAG_RELIABLE));
                };
                send({});
                send(joined);
                Network::Packet legacy;
                legacy.Write(static_cast<u8>(Network::IdRoomInformation))
                    .Write("Legacy")
                    .Write("")
                    .Write(u32{2})
                    .Write(host->address.port)
                    .Write("Game")
                    .Write("Host")
                    .Write(u32{1})
                    .Write("player")
                    .Write(Network::IPv4Address{192, 168, 0, 2})
                    .Write("Game")
                    .Write(u64{123})
                    .Write("1")
                    .Write("")
                    .Write("")
                    .Write("");
                send(legacy);
                legacy.Write(u64{123});
                send(legacy);
                send({});
                send(ChatFromRoom("still here"));
            }
        }
    }};

    const auto member = Network::GetRoomMember().lock();
    std::atomic<bool> chatted{};
    const auto handle = member->BindOnChatMessageReceived(
        [&](const Network::ChatEntry& chat) { chatted = chat.message == "still here"; });
    member->Join("player", "127.0.0.1", host->address.port, 0, Network::NoPreferredIP, "", "");
    CHECK(WaitUntil([&] { return chatted.load(); }));
    CHECK(member->GetState() == Network::RoomMember::State::Joined);
    CHECK(member->GetRoomInformationSnapshot().name == "Legacy");
    CHECK(member->GetRoomInformationSnapshot().preferred_game.id == 0);
    CHECK(member->GetMemberInformationSnapshot().size() == 1);
    const auto roster = Network::GetLobbyRoster(123);
    CHECK((roster && !roster->self.id && roster->peers.empty()));
    member->Leave();
    member->Unbind(handle);
    hosting = false;
    room.join();
}

TEST_CASE("A room takes nothing but a join request from a client who has not joined",
          "[network][room]") {
    const LocalRoom room{"password"};
    Player player{room, "password"};
    const auto address = player.member->GetFakeIpAddress();

    Client client{room.port};
    client.SendAndSettle(LdnPacket(OtherAddress, address, false));
    client.SendAndSettle(LdnPacket(OtherAddress, address, true));
    client.SendAndSettle(ProxyPacket(OtherAddress, address, false));
    client.SendAndSettle(ProxyPacket(OtherAddress, address, true));
    client.SendAndSettle(GameInfo("game"));
    client.SendAndSettle(Moderation(Network::IdModKick, "player"));
    // The room did not tell it who is there
    CHECK(client.messages.empty());
    CHECK(player.Proxy().empty());
    CHECK(player.Ldn().empty());

    // It can still join
    Send(client.peer, JoinRequest("client", "password"));
    CHECK(client.WaitFor([&] { return client.Got(Network::IdJoinSuccess); }));
    CHECK(client.Got(Network::IdRoomInformation));
}

TEST_CASE("A room has one member for each connection", "[network][room]") {
    const LocalRoom room;
    Client client{room.port};
    Send(client.peer, JoinRequest("first"));
    REQUIRE(client.WaitFor([&] { return client.Got(Network::IdJoinSuccess); }));
    client.SendAndSettle(JoinRequest("second"));
    CHECK(room.Nicknames() == std::vector<std::string>{"first"});

    enet_peer_disconnect(client.peer, 0);
    CHECK(client.WaitFor([&] { return client.disconnected && room.Nicknames().empty(); }));
}

TEST_CASE("A room sends packets with the address it gave to the sender", "[network][room]") {
    const LocalRoom room;
    Player player{room};
    const auto address = player.member->GetFakeIpAddress();
    Client client{room.port};
    Send(client.peer, JoinRequest("client"));
    REQUIRE(client.WaitFor([&] { return client.Got(Network::IdJoinSuccess); }));
    Network::IPv4Address sender{};
    for (const auto& member : room.room->GetRoomMemberList()) {
        if (member.nickname == "client") {
            sender = member.fake_ip;
        }
    }
    REQUIRE(sender != address);

    // The address of nobody, of another member and its own
    for (const auto& source : {OtherAddress, address, sender}) {
        for (const bool broadcast : {false, true}) {
            client.SendAndSettle(LdnPacket(source, address, broadcast));
            client.SendAndSettle(ProxyPacket(source, address, broadcast));
        }
    }
    CHECK(WaitUntil([&] { return player.Ldn().size() >= 6 && player.Proxy().size() >= 6; }));
    const auto ldn = player.Ldn();
    const auto proxy = player.Proxy();
    REQUIRE(ldn.size() == 6);
    REQUIRE(proxy.size() == 6);
    for (const auto& packet : ldn) {
        CHECK(packet.type == Network::LDNPacketType::Disconnect);
        CHECK(packet.local_ip == sender);
        CHECK(packet.remote_ip == address);
        CHECK(packet.data == std::vector<u8>{1, 2, 3});
    }
    for (const auto& packet : proxy) {
        CHECK(packet.local_endpoint.ip == sender);
        CHECK(packet.local_endpoint.portno == 1000);
        CHECK(packet.remote_endpoint.ip == address);
        CHECK(packet.remote_endpoint.portno == 2000);
        CHECK(packet.data == std::vector<u8>{4, 5, 6});
    }
}

TEST_CASE("A room drops packets too short for an address", "[network][room]") {
    const LocalRoom room;
    Player player{room};
    Client client{room.port};
    Send(client.peer, JoinRequest("client"));
    REQUIRE(client.WaitFor([&] { return client.Got(Network::IdJoinSuccess); }));
    for (const auto id : {Network::IdLdnPacket, Network::IdProxyPacket}) {
        Network::Packet packet;
        for (std::size_t size = 1; size < 6; ++size) {
            packet.Write(static_cast<u8>(size == 1 ? id : 0));
            client.SendAndSettle(packet);
        }
    }
    CHECK(player.Ldn().empty());
    CHECK(player.Proxy().empty());
    CHECK(room.Nicknames().size() == 2);
}

TEST_CASE("A room drops packets whose header is not whole", "[network][room]") {
    const LocalRoom room;
    Player player{room};
    const auto address = player.member->GetFakeIpAddress();
    Client client{room.port};
    Send(client.peer, JoinRequest("client"));
    REQUIRE(client.WaitFor([&] { return client.Got(Network::IdJoinSuccess); }));
    for (const bool broadcast : {false, true}) {
        for (const auto& packet : {LdnPacket(OtherAddress, address, broadcast),
                                   ProxyPacket(OtherAddress, address, broadcast)}) {
            for (std::size_t size = 1; size < packet.GetDataSize() - DataSize; ++size) {
                Send(client.peer, Cut(packet, size));
            }
        }
    }
    // These are whole, and arrive after the others
    client.SendAndSettle(LdnPacket(OtherAddress, address, false));
    client.SendAndSettle(ProxyPacket(OtherAddress, address, false));
    CHECK(WaitUntil([&] { return !player.Ldn().empty() && !player.Proxy().empty(); }));
    CHECK(player.Ldn().size() == 1);
    CHECK(player.Proxy().size() == 1);
    CHECK(room.Nicknames().size() == 2);
}

TEST_CASE("A room tells a client why it is out and then disconnects it", "[network][room]") {
    const LocalRoom room{"password", 3};
    const auto rejected = [&](const Network::Packet& request, u8 reason) {
        Client client{room.port};
        Send(client.peer, request);
        CHECK(client.WaitFor([&] { return client.disconnected; }));
        CHECK(client.messages == std::vector<u8>{reason});
    };
    Player host{room, "password", "host"};
    REQUIRE(host.member->GetState() == Network::RoomMember::State::Moderator);

    rejected(JoinRequest("client", "another"), Network::IdWrongPassword);
    rejected(JoinRequest("host", "password"), Network::IdNameCollision);
    rejected(JoinRequest("client", "password", Network::network_version + 1),
             Network::IdVersionMismatch);

    const auto removed = [&](Network::RoomMessageTypes type, u8 reason) {
        Client client{room.port};
        Client other{room.port};
        Send(client.peer, JoinRequest("client", "password"));
        REQUIRE(client.WaitFor([&] { return client.Got(Network::IdJoinSuccess); }));
        Send(other.peer, JoinRequest("other", "password"));
        REQUIRE(other.WaitFor([&] { return other.Got(Network::IdJoinSuccess); }));
        rejected(JoinRequest("fourth", "password"), Network::IdRoomIsFull);
        host.member->SendModerationRequest(type, "client");
        CHECK(client.WaitFor([&] { return client.disconnected; }));
        CHECK(client.Got(reason));
        CHECK(client.messages.back() == reason);
        CHECK_FALSE(other.WaitFor([&] { return other.disconnected; }, 100ms));
        CHECK(room.Nicknames() == std::vector<std::string>{"host", "other"});
        enet_peer_disconnect(other.peer, 0);
        CHECK(other.WaitFor([&] { return room.Nicknames().size() == 1; }));
    };
    removed(Network::IdModKick, Network::IdHostKicked);
    removed(Network::IdModBan, Network::IdHostBanned);
    rejected(JoinRequest("client", "password"), Network::IdHostBanned);
}

TEST_CASE("Clients who do not join leave room for others", "[network][room]") {
    const LocalRoom room{"password", 2};
    // More than the room has connections for, if it kept those of the first ones
    for (std::size_t round = 0; round < 2; ++round) {
        std::vector<std::unique_ptr<Client>> clients;
        for (std::size_t i = 0; i < 40; ++i) {
            clients.push_back(std::make_unique<Client>(room.port));
            // Some do not even ask
            if (i % 5 != 0) {
                Send(clients.back()->peer, JoinRequest("client", "another"));
                CHECK(clients.back()->WaitFor(
                    [&] { return clients.back()->Got(Network::IdWrongPassword); }));
            }
        }
        CHECK(room.Nicknames().empty());
        {
            Player player{room, "password"};
            CHECK(room.Nicknames() == std::vector<std::string>{"player"});
        }
        const auto start = std::chrono::steady_clock::now();
        // All at once, since the room also loses the clients who do not answer it
        std::size_t connected = clients.size();
        while (connected != 0 && std::chrono::steady_clock::now() - start < 12s) {
            connected = std::ranges::count_if(clients, [](const auto& client) {
                return !client->WaitFor([&] { return client->disconnected; }, 1ms);
            });
        }
        CHECK(connected == 0);
    }
}

TEST_CASE("A room member who is rejected knows why", "[network][room]") {
    const LocalRoom room{"password"};
    const auto member = Network::GetRoomMember().lock();
    std::mutex mutex;
    std::vector<Network::RoomMember::Error> errors;
    const auto handle = member->BindOnError([&](const Network::RoomMember::Error& error) {
        std::scoped_lock lock{mutex};
        errors.push_back(error);
    });
    member->Join("player", "127.0.0.1", room.port, 0, Network::NoPreferredIP, "another", "");
    CHECK(WaitUntil([&] { return member->GetState() == Network::RoomMember::State::Idle; }));
    const auto start = std::chrono::steady_clock::now();
    member->Leave();
    CHECK(std::chrono::steady_clock::now() - start < 3s);
    CHECK(errors == std::vector{Network::RoomMember::Error::WrongPassword});
    member->Unbind(handle);

    // And it can try again
    Player player{room, "password"};
    CHECK(room.Nicknames() == std::vector<std::string>{"player"});
}

TEST_CASE("A room member can try again when the room disconnects it before it joins",
          "[network][room]") {
    const NetworkScope network;
    const Host host = LocalHost();
    std::atomic<bool> hosting{true};
    std::atomic<bool> joinable{};
    std::thread room{[&] {
        while (hosting) {
            ENetEvent event{};
            if (enet_host_service(host.get(), &event, 5) <= 0 ||
                event.type != ENET_EVENT_TYPE_RECEIVE) {
                continue;
            }
            const bool join =
                event.packet->dataLength != 0 && event.packet->data[0] == Network::IdJoinRequest;
            enet_packet_destroy(event.packet);
            if (join && joinable) {
                Network::Packet joined;
                joined.Write(static_cast<u8>(Network::IdJoinSuccess));
                joined.Write(Network::IPv4Address{192, 168, 0, 2});
                enet_peer_send(event.peer, 0,
                               enet_packet_create(joined.GetData(), joined.GetDataSize(),
                                                  ENET_PACKET_FLAG_RELIABLE));
            } else if (join) {
                enet_peer_disconnect(event.peer, 0);
            }
        }
    }};

    const auto member = Network::GetRoomMember().lock();
    std::mutex mutex;
    std::vector<Network::RoomMember::Error> errors;
    const auto handle = member->BindOnError([&](const Network::RoomMember::Error& error) {
        std::scoped_lock lock{mutex};
        errors.push_back(error);
    });
    const auto join = [&] {
        member->Join("player", "127.0.0.1", host->address.port, 0, Network::NoPreferredIP, "", "");
    };
    join();
    CHECK(WaitUntil([&] {
        std::scoped_lock lock{mutex};
        return !errors.empty();
    }));
    CHECK(member->GetState() == Network::RoomMember::State::Idle);

    // Without waiting for the room that is gone
    joinable = true;
    const auto start = std::chrono::steady_clock::now();
    join();
    CHECK(WaitUntil([&] { return member->GetState() == Network::RoomMember::State::Joined; }));
    CHECK(std::chrono::steady_clock::now() - start < 3s);
    {
        std::scoped_lock lock{mutex};
        CHECK(errors == std::vector{Network::RoomMember::Error::CouldNotConnect});
    }
    member->Leave();
    member->Unbind(handle);
    hosting = false;
    room.join();
}
