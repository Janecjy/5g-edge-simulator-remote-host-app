#include <arpa/inet.h>
#include <csignal>
#include <chrono>
#include <cstring>
#include <iostream>
#include <map>
#include <string>
#include <thread>
#include <unistd.h>
#include <vector>

using SteadyClock = std::chrono::steady_clock;
static volatile std::sig_atomic_t g_stop = 0;

void sigint_handler(int) { g_stop = 1; }

struct SenderStats {
    uint64_t packets{0};
    uint64_t bytes{0};
};

int main(int argc, char* argv[])
{
    // ---- Defaults (similar spirit to ns-3 UdpServer) ----
    uint16_t port = 9999;
    int      reportIntervalSec = 1;
    int      durationSec = -1;         // <0 means run until Ctrl+C
    size_t   recvBufSize = 64 * 1024;  // 64 KiB

    // ---- Tiny arg parser ----
    for (int i = 1; i < argc; ++i) {
        std::string a = argv[i];
        auto need = [&](const char* name) {
            if (i + 1 >= argc) {
                std::cerr << "Missing value for " << name << "\n";
                std::exit(2);
            }
            return std::string(argv[++i]);
        };
        if (a == "--port")              port = static_cast<uint16_t>(std::stoi(need("--port")));
        else if (a == "--report-interval") reportIntervalSec = std::stoi(need("--report-interval"));
        else if (a == "--duration")     durationSec = std::stoi(need("--duration"));
        else if (a == "--buf")          recvBufSize = static_cast<size_t>(std::stoul(need("--buf")));
        else if (a == "-h" || a == "--help") {
            std::cout <<
              "Usage: udp_server [--port N] [--report-interval S] [--duration S] [--buf BYTES]\n";
            return 0;
        }
    }

    // ---- Setup signal handler for Ctrl+C ----
    std::signal(SIGINT, sigint_handler);
    std::signal(SIGTERM, sigint_handler);

    // ---- Create socket ----
    int sock = ::socket(AF_INET, SOCK_DGRAM, 0);
    if (sock < 0) {
        std::perror("socket");
        return 1;
    }

    // Reuse addr (helpful during restarts)
    int yes = 1;
    if (::setsockopt(sock, SOL_SOCKET, SO_REUSEADDR, &yes, sizeof(yes)) < 0) {
        std::perror("setsockopt(SO_REUSEADDR)");
        // not fatal
    }

    // Optionally enlarge receive buffer
    if (::setsockopt(sock, SOL_SOCKET, SO_RCVBUF, &recvBufSize, sizeof(recvBufSize)) < 0) {
        std::perror("setsockopt(SO_RCVBUF)");
        // not fatal
    }

    // ---- Bind to 0.0.0.0:port ----
    sockaddr_in addr{};
    addr.sin_family = AF_INET;
    addr.sin_addr.s_addr = htonl(INADDR_ANY);
    addr.sin_port = htons(port);

    if (::bind(sock, reinterpret_cast<sockaddr*>(&addr), sizeof(addr)) < 0) {
        std::perror("bind");
        ::close(sock);
        return 1;
    }

    // ---- Set 1s recv timeout so we can print periodic stats ----
    timeval tv{};
    tv.tv_sec = 1;
    tv.tv_usec = 0;
    if (::setsockopt(sock, SOL_SOCKET, SO_RCVTIMEO, &tv, sizeof(tv)) < 0) {
        std::perror("setsockopt(SO_RCVTIMEO)");
        // not fatal; we can still block forever
    }

    std::vector<uint8_t> buf(recvBufSize);
    uint64_t totalPackets = 0;
    uint64_t totalBytes   = 0;
    std::map<std::string, SenderStats> perSender;

    auto start       = SteadyClock::now();
    auto lastReport  = start;
    std::cout << "UDP server listening on 0.0.0.0:" << port
              << "  (report interval " << reportIntervalSec << "s)\n";

    while (!g_stop) {
        // Stop after duration if requested
        if (durationSec >= 0) {
            auto elapsed = std::chrono::duration_cast<std::chrono::seconds>(SteadyClock::now() - start).count();
            if (elapsed >= durationSec) {
                break;
            }
        }

        sockaddr_in src{};
        socklen_t slen = sizeof(src);
        ssize_t n = ::recvfrom(sock, buf.data(), buf.size(), 0,
                               reinterpret_cast<sockaddr*>(&src), &slen);

        if (n < 0) {
            // EAGAIN/EWOULDBLOCK because of timeout -> check for periodic report
            if (errno == EAGAIN || errno == EWOULDBLOCK) {
                // fall through to reporting
            } else if (errno == EINTR) {
                // interrupted by signal; loop again to possibly exit
            } else {
                std::perror("recvfrom");
                // keep running
            }
        } else if (n == 0) {
            // UDP: n==0 is unusual; continue
        } else {
            // Update counters
            totalPackets++;
            totalBytes += static_cast<uint64_t>(n);

            char ip[INET_ADDRSTRLEN]{};
            ::inet_ntop(AF_INET, &src.sin_addr, ip, sizeof(ip));
            uint16_t sport = ntohs(src.sin_port);
            std::string key = std::string(ip) + ":" + std::to_string(sport);
            auto& s = perSender[key];
            s.packets++;
            s.bytes += static_cast<uint64_t>(n);
        }

        // Periodic report
        auto now = SteadyClock::now();
        auto since = std::chrono::duration_cast<std::chrono::seconds>(now - lastReport).count();
        if (since >= reportIntervalSec) {
            double intervalSec = std::chrono::duration_cast<std::chrono::duration<double>>(now - lastReport).count();
            static uint64_t lastPkts = 0, lastBytes = 0;
            uint64_t dPkts = totalPackets - lastPkts;
            uint64_t dByts = totalBytes   - lastBytes;
            double   Mbps  = (intervalSec > 0.0) ? (dByts * 8.0 / 1e6 / intervalSec) : 0.0;

            std::cout << "[+" << since << "s] "
                      << "total_pkts=" << totalPackets
                      << " total_bytes=" << totalBytes
                      << " rate_pkts=" << dPkts
                      << " rate_Mbps="  << Mbps
                      << " unique_senders=" << perSender.size()
                      << "\n";

            lastReport = now;
            lastPkts = totalPackets;
            lastBytes = totalBytes;
        }
    }

    ::close(sock);

    // ---- Final summary ----
    auto elapsed = std::chrono::duration_cast<std::chrono::duration<double>>(SteadyClock::now() - start).count();
    double avgMbps = (elapsed > 0.0) ? (totalBytes * 8.0 / 1e6 / elapsed) : 0.0;

    std::cout << "\n=== UDP Server Summary ===\n";
    std::cout << "Elapsed (s):     " << elapsed << "\n";
    std::cout << "Total packets:   " << totalPackets << "\n";
    std::cout << "Total bytes:     " << totalBytes << "\n";
    std::cout << "Avg throughput:  " << avgMbps << " Mbps\n";
    std::cout << "Senders:         " << perSender.size() << "\n";
    for (const auto& [k, s] : perSender) {
        std::cout << "  " << k << "  pkts=" << s.packets << " bytes=" << s.bytes << "\n";
    }
    return 0;
}
