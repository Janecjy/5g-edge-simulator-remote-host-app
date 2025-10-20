// udp_client_ipv4_ns3_like.cpp
// Build: g++ -O2 -std=c++17 udp_client_ipv4_ns3_like.cpp -o udpclient
// Usage: ./udpclient --ip 192.0.2.1 --port 9000 --packetSize 1024 --intervalMs 100 --maxPackets 100
//
// Behavior: sends fixed-size UDP datagrams to an IPv4 address/port at a fixed interval.
// Payload header = 12 bytes: [seq(uint32_t, network endian)][timestamp_us(uint64_t, network endian)]
// NOTE: packetSize must be >= 12.

#include <arpa/inet.h>
#include <chrono>
#include <csignal>
#include <cstring>
#include <iostream>
#include <netinet/in.h>
#include <string>
#include <thread>
#include <unistd.h>
#include <vector>

namespace {
volatile std::sig_atomic_t g_stop = 0;
void on_sigint(int){ g_stop = 1; }

uint64_t htonll(uint64_t v) {
#if __BYTE_ORDER == __LITTLE_ENDIAN
    return (uint64_t)htonl((uint32_t)(v >> 32)) | ((uint64_t)htonl((uint32_t)(v & 0xFFFFFFFF)) << 32);
#else
    return v;
#endif
}

struct Config {
    std::string ip = "127.0.0.1";
    uint16_t port = 9;
    int packetSize = 1024;
    int intervalMs = 1000;
    uint64_t maxPackets = 1; // 0 = forever
};

void usage(const char* prog) {
    std::cerr <<
      "Usage: " << prog
      << " [--ip A.B.C.D] [--port N] [--packetSize N] [--intervalMs N] [--maxPackets N]\n"
      << "Defaults: --ip 127.0.0.1 --port 9 --packetSize 1024 --intervalMs 1000 --maxPackets 1\n";
}

bool parseArgs(int argc, char** argv, Config& cfg) {
    for (int i = 1; i < argc; ++i) {
        std::string a = argv[i];
        auto need = [&](const char* name)->std::string {
            if (i + 1 >= argc) { std::cerr << "Missing value for " << name << "\n"; std::exit(1); }
            return argv[++i];
        };
        if (a == "--ip") cfg.ip = need("--ip");
        else if (a == "--port") cfg.port = static_cast<uint16_t>(std::stoi(need("--port")));
        else if (a == "--packetSize") cfg.packetSize = std::stoi(need("--packetSize"));
        else if (a == "--intervalMs") cfg.intervalMs = std::stoi(need("--intervalMs"));
        else if (a == "--maxPackets") cfg.maxPackets = std::stoull(need("--maxPackets"));
        else if (a == "-h" || a == "--help") { usage(argv[0]); return false; }
        else { std::cerr << "Unknown arg: " << a << "\n"; usage(argv[0]); return false; }
    }
    if (cfg.packetSize < 12) {
        std::cerr << "packetSize must be >= 12 (seq+timestamp header is 12 bytes)\n";
        return false;
    }
    if (cfg.intervalMs < 0) cfg.intervalMs = 0;
    return true;
}
} // namespace

int main(int argc, char** argv) {
    std::signal(SIGINT, on_sigint);

    Config cfg;
    if (!parseArgs(argc, argv, cfg)) return 1;

    // Build IPv4 destination sockaddr_in
    sockaddr_in dst{};
    dst.sin_family = AF_INET;
    dst.sin_port = htons(cfg.port);
    if (inet_pton(AF_INET, cfg.ip.c_str(), &dst.sin_addr) != 1) {
        std::cerr << "Invalid IPv4 address: " << cfg.ip << "\n";
        return 1;
    }

    // Create IPv4 UDP socket
    int sock = ::socket(AF_INET, SOCK_DGRAM, 0);
    if (sock < 0) {
        std::cerr << "socket(): " << std::strerror(errno) << "\n";
        return 1;
    }

    // Optional: set a larger send buffer if blasting fast
    // int sndbuf = 1<<20; setsockopt(sock, SOL_SOCKET, SO_SNDBUF, &sndbuf, sizeof(sndbuf));

    std::vector<uint8_t> buf(static_cast<size_t>(cfg.packetSize), 0);
    uint64_t sent = 0;
    uint32_t seq = 0;
    auto next_send = std::chrono::steady_clock::now();

    std::cout << "Sending to " << cfg.ip << ":" << cfg.port
              << " size=" << cfg.packetSize
              << " intervalMs=" << cfg.intervalMs
              << " maxPackets=" << cfg.maxPackets << "\n";

    while (!g_stop && (cfg.maxPackets == 0 || sent < cfg.maxPackets)) {
        // Header: seq (4) + timestamp_us (8)
        uint32_t seq_net = htonl(seq);
        std::memcpy(buf.data(), &seq_net, sizeof(seq_net));

        auto now = std::chrono::time_point_cast<std::chrono::microseconds>(
            std::chrono::system_clock::now());
        uint64_t ts_us = static_cast<uint64_t>(now.time_since_epoch().count());
        uint64_t ts_net = htonll(ts_us);
        std::memcpy(buf.data() + 4, &ts_net, sizeof(ts_net));
        
        ssize_t n = ::sendto(sock, buf.data(), buf.size(), 0,
                             reinterpret_cast<sockaddr*>(&dst), sizeof(dst));
        if (n < 0) {
            std::cerr << "sendto(): " << std::strerror(errno) << "\n";
            break;
        }
        ++sent; ++seq;
        std::cout << "Sent packet seq=" << (seq - 1) << " size=" << n << "\n";
        if (cfg.intervalMs > 0) {
            next_send += std::chrono::milliseconds(cfg.intervalMs);
            std::this_thread::sleep_until(next_send);
        }
    }

    std::cout << "Done. Packets sent: " << sent << "\n";
    ::close(sock);
    return 0;
}
