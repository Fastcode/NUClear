/*
 * MIT License
 *
 * Copyright (c) 2026 NUClear Contributors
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


// Windows can't do this test as it doesn't have file descriptors
#ifndef _WIN32

    #include <arpa/inet.h>
    #include <fcntl.h>
    #include <netinet/in.h>
    #include <sys/socket.h>
    #include <unistd.h>

    #include <array>
    #include <catch2/catch_message.hpp>
    #include <catch2/catch_test_macros.hpp>
    #include <memory>
    #include <string>
    #include <vector>

    #include "nuclear"
    #include "test_util/TestBase.hpp"
    #include "test_util/common.hpp"

/**
 * A UDP socket has no end of file: an empty datagram, or a read event for a datagram another reader already took,
 * leaves no bytes available, but more datagrams can still arrive. The IO reaction must keep firing after one.
 */
class TestReactor : public test_util::TestBase<TestReactor> {
public:
    TestReactor(std::unique_ptr<NUClear::Environment> environment) : TestBase(std::move(environment), false) {

        receiver = ::socket(AF_INET, SOCK_DGRAM, 0);
        sender   = ::socket(AF_INET, SOCK_DGRAM, 0);
        ::fcntl(receiver.get(), F_SETFL, ::fcntl(receiver.get(), F_GETFL) | O_NONBLOCK);

        sockaddr_in address{};
        address.sin_family      = AF_INET;
        address.sin_addr.s_addr = htonl(INADDR_LOOPBACK);
        address.sin_port        = 0;
        ::bind(receiver.get(), reinterpret_cast<sockaddr*>(&address), sizeof(address));
        socklen_t length = sizeof(address);
        ::getsockname(receiver.get(), reinterpret_cast<sockaddr*>(&address), &length);
        ::connect(sender.get(), reinterpret_cast<sockaddr*>(&address), sizeof(address));

        on<IO>(receiver.get(), IO::READ | IO::CLOSE).then([this](const IO::Event& e) {
            if ((e.events & IO::READ) != 0) {
                std::array<char, 16> buffer{};
                for (auto bytes = ::recv(e.fd, buffer.data(), buffer.size(), 0); bytes >= 0;
                     bytes      = ::recv(e.fd, buffer.data(), buffer.size(), 0)) {
                    events.push_back("Read " + std::to_string(bytes) + " bytes");
                    if (bytes == 0) {
                        // The empty datagram has been taken, so the socket must still report the next one
                        ::send(sender.get(), "Hello", 5, 0);
                    }
                    else {
                        powerplant.shutdown();
                    }
                }
            }
            if ((e.events & IO::CLOSE) != 0) {
                events.push_back("Closed socket");
                powerplant.shutdown();
            }
        });

        on<Startup>().then([this] { ::send(sender.get(), "", 0, 0); });
    }

    NUClear::util::FileDescriptor receiver;
    NUClear::util::FileDescriptor sender;

    /// Events that occur during the test
    std::vector<std::string> events;
};

TEST_CASE("IO keeps watching a UDP socket after an empty datagram", "[api][io][udp]") {
    NUClear::Configuration config;
    config.default_pool_concurrency = 1;
    NUClear::PowerPlant plant(config);
    test_util::add_tracing(plant);
    plant.install<NUClear::extension::IOController>();
    const auto& reactor = plant.install<TestReactor>();
    plant.start();

    const std::vector<std::string> expected = {
        "Read 0 bytes",
        "Read 5 bytes",
    };

    // Make an info print the diff in an easy to read way if we fail
    INFO(test_util::diff_string(expected, reactor.events));

    REQUIRE(reactor.events == expected);
}

#else

    #include <catch2/catch_message.hpp>
    #include <catch2/catch_test_macros.hpp>

TEST_CASE("IO keeps watching a UDP socket after an empty datagram", "[api][io][udp]") {
    SUCCEED("This test is not supported on Windows");
}

#endif  // _WIN32
