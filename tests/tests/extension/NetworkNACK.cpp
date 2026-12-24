/*
 * MIT License
 *
 * Copyright (c) 2024 NUClear Contributors
 *
 * This file is part of the NUClear codebase.
 * See https://github.com/Fastcode/NUClear for further info.
 *
 * Permission is hereby granted, free of charge, to any person obtaining a copy of this software and associated
 * documentation files (the "Software"), to deal in the Software without restriction, including without limitation the
 * rights to use, copy, modify, merge, publish, distribute, sublicense, and/or sell copies of the Software, and to
 * permit persons to whom the Software is furnished to do so, subject to the following conditions:
 *
 * The above copyright notice and this permission notice shall be included in all copies or substantial portions of the
 * Software.
 *
 * THE SOFTWARE IS PROVIDED "AS IS", WITHOUT WARRANTY OF ANY KIND, EXPRESS OR IMPLIED, INCLUDING BUT NOT LIMITED TO THE
 * WARRANTIES OF MERCHANTABILITY, FITNESS FOR A PARTICULAR PURPOSE AND NONINFRINGEMENT. IN NO EVENT SHALL THE AUTHORS OR
 * COPYRIGHT HOLDERS BE LIABLE FOR ANY CLAIM, DAMAGES OR OTHER LIABILITY, WHETHER IN AN ACTION OF CONTRACT, TORT OR
 * OTHERWISE, ARISING FROM, OUT OF OR IN CONNECTION WITH THE SOFTWARE OR THE USE OR OTHER DEALINGS IN THE SOFTWARE.
 */

#include <array>
#include <catch2/catch_test_macros.hpp>
#include <chrono>
#include <cstdint>
#include <cstring>
#include <string>
#include <system_error>
#include <vector>

#include "extension/network/NUClearNetwork.hpp"
#include "extension/network/wire_protocol.hpp"
#include "util/FileDescriptor.hpp"
#include "util/network/sock_t.hpp"
#include "util/platform.hpp"

#ifndef _WIN32
    #include <sys/select.h>
#endif  // _WIN32

namespace {

using NUClear::extension::network::AnnouncePacket;
using NUClear::extension::network::DATA;
using NUClear::extension::network::DATA_RETRANSMISSION;
using NUClear::extension::network::DataPacket;
using NUClear::extension::network::NACKPacket;
using NUClear::extension::network::NUClearNetwork;
using NUClear::extension::network::PacketHeader;
using NUClear::extension::network::Type;

/// A hand driven peer on the loopback interface so the test can choose exactly which packets it asks for again
class Peer {
public:
    Peer() : fd(::socket(AF_INET, SOCK_DGRAM, IPPROTO_UDP)) {
        NUClear::util::network::sock_t address{};
        address.ipv4.sin_family      = AF_INET;
        address.ipv4.sin_addr.s_addr = htonl(INADDR_LOOPBACK);
        socklen_t len                = sizeof(address);
        if (!fd.valid() || ::bind(fd.get(), &address.sock, address.size()) != 0
            || ::getsockname(fd.get(), &address.sock, &len) != 0) {
            throw std::system_error(network_errno, std::system_category(), "Unable to open the peer socket");
        }
        port = ntohs(address.ipv4.sin_port);
    }

    /// Send some bytes to a port on the loopback interface
    void send(const std::vector<uint8_t>& data, in_port_t to_port) {
        NUClear::util::network::sock_t to{};
        to.ipv4.sin_family      = AF_INET;
        to.ipv4.sin_addr.s_addr = htonl(INADDR_LOOPBACK);
        to.ipv4.sin_port        = htons(to_port);
        const auto sent         = ::sendto(fd.get(),
                                   reinterpret_cast<const char*>(data.data()),
                                   static_cast<socklen_t>(data.size()),
                                   0,
                                   &to.sock,
                                   to.size());
        REQUIRE(sent == static_cast<decltype(sent)>(data.size()));
    }

    /// Receive the headers of the data packets of one type until none arrive for the timeout
    std::vector<DataPacket> receive(const Type& type, const std::chrono::milliseconds& timeout) {
        std::vector<DataPacket> packets;
        while (readable(timeout)) {
            std::array<char, 1500> buffer{};
            const auto received = ::recv(fd.get(), buffer.data(), static_cast<socklen_t>(buffer.size()), 0);
            DataPacket packet;
            if (received >= static_cast<decltype(received)>(sizeof(DataPacket) - 1)) {
                std::memcpy(&packet, buffer.data(), sizeof(DataPacket));
                if (packet.type == type) {
                    packets.push_back(packet);
                }
            }
        }
        return packets;
    }

    in_port_t port{0};

private:
    bool readable(const std::chrono::milliseconds& timeout) {
        fd_set fds;
        FD_ZERO(&fds);
        FD_SET(fd.get(), &fds);
        timeval tv{};
        tv.tv_usec = static_cast<decltype(tv.tv_usec)>(std::chrono::microseconds(timeout).count());
        return ::select(static_cast<int>(fd.get()) + 1, &fds, nullptr, nullptr, &tv) > 0;
    }

    NUClear::util::FileDescriptor fd;
};

}  // namespace

SCENARIO("Only the packets named in a NACK are retransmitted", "[extension][network]") {

    GIVEN("A network with a peer that has been sent a reliable message in several packets") {
        constexpr uint16_t n_packets = 10;
        // An MTU that leaves 32 bytes of data in each packet
        constexpr uint16_t data_per_packet = 32;
        constexpr uint16_t mtu             = data_per_packet + (sizeof(DataPacket) - 1) + 40 + 8;

        // Borrow a port that nothing is using
        const in_port_t announce_port = Peer().port;

        bool joined = false;
        NUClearNetwork network;
        network.set_packet_callback([](const NUClearNetwork::NetworkTarget& /*target*/,
                                       const uint64_t& /*hash*/,
                                       const bool& /*reliable*/,
                                       const std::vector<uint8_t>& /*payload*/) {});
        network.set_join_callback(
            [&](const NUClearNetwork::NetworkTarget& target) { joined = joined || target.name == "peer"; });
        network.set_leave_callback([](const NUClearNetwork::NetworkTarget& /*target*/) {});
        network.set_next_event_callback([](std::chrono::steady_clock::time_point /*time*/) {});
        network.reset("node", "127.0.0.1", announce_port, "127.0.0.1", mtu);

        // Announce ourselves so that the network will send to us
        Peer peer;
        const std::string name = "peer";
        std::vector<uint8_t> announce(sizeof(AnnouncePacket) + name.size(), 0);
        const AnnouncePacket announce_header;
        std::memcpy(announce.data(), &announce_header, sizeof(PacketHeader));
        std::memcpy(announce.data() + sizeof(PacketHeader), name.data(), name.size());
        const auto deadline = std::chrono::steady_clock::now() + std::chrono::seconds(5);
        peer.send(announce, announce_port);
        while (!joined && std::chrono::steady_clock::now() < deadline) {
            network.process();
        }
        REQUIRE(joined);

        const std::vector<uint8_t> payload(((n_packets - 1) * data_per_packet) + 1, 0x55);
        network.send(0x1234, payload, "peer", true);
        const auto sent = peer.receive(DATA, std::chrono::milliseconds(50));
        REQUIRE(sent.size() == n_packets);

        WHEN("The peer NACKs some of the packets") {
            const std::vector<uint16_t> missing = {2, 5, 9};

            NACKPacket nack_header;
            nack_header.packet_id    = sent.front().packet_id;
            nack_header.packet_count = sent.front().packet_count;
            std::vector<uint8_t> nack(sizeof(NACKPacket) + (n_packets / 8), 0);
            std::memcpy(nack.data(), &nack_header, sizeof(NACKPacket));
            for (const auto& m : missing) {
                nack[sizeof(NACKPacket) - 1 + (m / 8)] |= static_cast<uint8_t>(1 << (m % 8));
            }
            peer.send(nack, announce_port);
            // Give the packet some time to arrive, this is well under the time before an automatic retransmission
            const auto stop = std::chrono::steady_clock::now() + std::chrono::milliseconds(50);
            while (std::chrono::steady_clock::now() < stop) {
                network.process();
            }

            THEN("Exactly those packets are sent again") {
                std::vector<uint16_t> resent;
                for (const auto& packet : peer.receive(DATA_RETRANSMISSION, std::chrono::milliseconds(50))) {
                    resent.push_back(packet.packet_no);
                }
                CHECK(resent == missing);
            }
        }
    }
}
