// Guition ground radio: Ethernet/OTA, C6 SDIO proxy, L3 and USB.
// L3 upstreams: 0 clock sync (krono SynchServer, UDP console 5110), 1 video,
// 2 bandwidth tester (app_bwtest, UDP console 5100), 3 rover_sample RC /
// telemetry (bridged, see below), 4 rover L3 m-plane (UDP 2410), 5 rover C6
// m-plane (UDP 2420), 6 rover vstreamer m-plane (UDP 5092), 7 rover tester
// m-plane (UDP 5102), 8 rover clock-sync m-plane (UDP 5112), 9 rover udp_ota
// (app, C6 and config files, UDP 2430), 10 rover system m-plane (get sys
// cpu / heap / stack, UDP 5132), 11 rover files (udpfs, UDP 2440), 12 rover csv
// log lines (stats_service; forwarded unchanged to USB channel 6). 4-11 are
// udp_server upstreams: replies go to the last sender, one operator at a time.
// Buses as on the rover, swapped: sync a1/b2, video d4/c3, tester e5/f6,
// rover_sample 28/17, L3 m-plane a6/6a, C6 m-plane c7/7c, vstreamer m-plane
// d8/8d, tester console b4/4b, sync console c5/5c, udp_ota e9/9e, system
// m-plane f3/3f, udpfs b1/1b, csv log d2/2d.
// USB IDs: 0 video, 1 MSP DisplayPort (TBA), 2 MSP RC telemetry (rover_sample),
// 3 sync (krono synch requests from the Android app, answered against this
// board's clock), 4 cli, 6 csv-log (csv-logger lines of this board and the
// rover, one datagram each; the phone writes the files).
#include <inttypes.h>
#include <stdio.h>

#include "WinjectL3.h"
#include "winject_fec/rs_kernel.hpp"
#include "winject_l3/Console.h"
#include "apps/bwtest/Bwtest.h"
#include "synch/SynchGpio.h"
#include "esp_eth.h"
#include "esp_idf_version.h"
#if ESP_IDF_VERSION >= ESP_IDF_VERSION_VAL(6, 0, 0)
#include "esp_eth_phy_ip101.h"
#endif
#include "esp_heap_caps.h"
#include "esp_timer.h"
#include <vector>
#include <string>
#include "esp_event.h"
#include "esp_log.h"
#include "esp_netif.h"
#include "esp_netif_sntp.h"
#include "esp_sntp.h"
#include "esp_pthread.h"
#include "applets.hpp"
#include "sys_applet/applet.hpp"
#include "sys_applet/queries.hpp"
#include "stats_service/stats_service.hpp"
#include "freertos/FreeRTOS.h"
#include "freertos/task.h"
#include "nvs_flash.h"
#include "usb_upstream.hpp"
#include "ground_video.hpp"
#include "winject_proxy.h"
#include <arpa/inet.h>
#include <pthread.h>
#include <bfc/cv_reactor.hpp>
#include <algorithm>
#include <atomic>
#include <cstring>
#include <optional>
#include <deque>
#include <memory>
#include <mutex>
#include <sys/socket.h>
#include <thread>
#include <chrono>
#include "utils/NetUtil.h"

static const char *TAG = "rover_ground";
namespace {
// The app reactor, a bfc::default_reactor<> registered as "apps" in
// bfc::default_reactor_registry: the applets attach to it by name. Socket and
// queue callbacks only (no flash), so a PSRAM stack; priority 12, for the
// clock-sync server's reference timestamps.
constexpr const char *apps_reactor_name = "apps";
std::shared_ptr<bfc::default_reactor<>> apps_reactor;
// At most this many datagrams per socket or queue per reactor pass (the
// reactor comes back for the rest).
constexpr size_t max_batch = 16;
constexpr const char *radio_tx_name = "ground-radio-tx";
constexpr const char *radio_rx_name = "ground-radio-rx";
constexpr const char *radio_reactor_name = "ground-radio";
std::shared_ptr<winject::core::ReactiveLossyQueue> radio_tx, radio_rx;
std::shared_ptr<bfc::cv_reactor<>> radio_reactor;
void *run_radio_reactor(void *) { radio_reactor->run(); return nullptr; }
// CPU share per task since the previous print (sys-applet-esp32p4's format:
// name:core:prio:percent, busiest first).
void print_cpu() {
    static sys_applet::cpu_window window;
    printf("GROUND_CPU %s\n", window.line().c_str());
}

// The applets' upstreams: QUEUE_FORWARDING on named queues (L3's `rx` =
// <name>_tx, the app's send side; `tx` = <name>_rx) with L3's side on the
// ground-radio reactor. Registered before L3 starts; the applets find them
// by name and are woken when L3 pushes.
struct app_upstream {
    applets::upstream_names names;
    size_t capacity;
};
const app_upstream synch_up{{"synch_tx", "synch_rx"}, 16};
const app_upstream bwtest_up{{"bwtest_tx", "bwtest_rx"}, 256};
const app_upstream rc_up_queues{{"rc_tx", "rc_rx"}, 16};
// Upstream 12: the rover's csv-logger lines arrive on csv_rx (csv_tx is the
// rover-bound side, unused here). A tick's burst is ~50 datagrams.
const app_upstream csv_up_queues{{"csv_tx", "csv_rx"}, 128};

// The clock-sync server, the reference clock: answers each request as it
// arrives, on the app reactor. The rover's sync pulse arrives on GPIO20 (JP1
// pin 17): active low, Hi-Z at rest, pulled up here.
constexpr int synch_capture_gpio = 20;

void start_rc_bridge();
void start_cli_bridge();
void start_csv_bridge();
// USB console bridge counters (channel 4, see start_cli_bridge).
std::atomic<uint32_t> cli_requests{0}, cli_replies{0}, cli_drops{0};
// MSP 0x4230 link frames sent to the phone (see start_link_stats_poll).
std::atomic<uint32_t> link_frames{0};

// Configures and starts the applets on the app reactor and their named
// queues, before L3 starts. They live for the program.
void start_applets() {
    static applets::SynchServerApplet synch;
    applets::synch_server_config sc;
    sc.reactor = apps_reactor_name;
    sc.data = synch_up.names;
    sc.edges = krono::start_gpio_edge_capture(synch_capture_gpio);
    if (!synch.configure(sc) || !synch.start()) printf("GROUND_SYNCH_EXIT rc=1\n");

    // Console and receive side on the reactor; only an active sender gets a
    // transient low-priority thread.
    static applets::BwtestApplet bwtest;
    applets::bwtest_config bw;
    bw.reactor = apps_reactor_name;
    bw.data = bwtest_up.names;
    auto sender = esp_pthread_get_default_config();
    sender.stack_size = 6 * 1024;
    sender.prio = 5;
    sender.thread_name = "bwtest";
    sender.stack_alloc_caps = MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT;  // no flash I/O
    bw.sender = sender;
    if (!bwtest.configure(bw) || !bwtest.start()) printf("GROUND_BWTEST_EXIT rc=1\n");

    // This board's system queries (get sys cpu / heap / stack / ...) on UDP
    // 5130; the rover's are relayed on 5132 (upstream 10).
    static sys_applet::Applet sys;
    // `get sys proxy`: the SDIO proxy's d-plane and link counters (since boot),
    // the same numbers as GROUND_PROXY_STATS on serial, plus the radio RX
    // queue's current depth. Tells SDIO parse loss (link_rx_bad / link_rx_err)
    // from frames the full radio RX queue evicted (dup_evict).
    sys.add_query("proxy", [] {
        winject_proxy_stats_t ps;
        sdio_link_host_stats_t ls;
        winject_proxy_get_stats(&ps);
        sdio_link_host_get_stats(&ls);
        char b[512];
        std::snprintf(b, sizeof(b),
                      "mreq=%" PRIu32 " mrep=%" PRIu32 " mdrop=%" PRIu32 " ddown=%" PRIu32
                      " ddown_drop=%" PRIu32 " dup=%" PRIu32 " dup_nopeer=%" PRIu32 " dup_fail=%" PRIu32
                      " dup_evict=%" PRIu32 " link_rx_msgs=%" PRIu32 " link_rx_reads=%" PRIu32
                      " link_rx_bad=%" PRIu32 " link_rx_err=%" PRIu32 " link_tx_msgs=%" PRIu32
                      " link_tx_err=%" PRIu32 " link_tx_credit_waits=%" PRIu32 " link_downs=%" PRIu32
                      " link_ups=%" PRIu32 " radio_rx_depth=%zu radio_rx_capacity=%zu",
                      ps.mplane_requests, ps.mplane_replies, ps.mplane_dropped, ps.dplane_down,
                      ps.dplane_down_dropped, ps.dplane_up, ps.dplane_up_no_peer, ps.dplane_up_failed,
                      ps.dplane_up_evicted, ls.rx_msgs, ls.rx_reads, ls.rx_bad, ls.rx_errors,
                      ls.tx_msgs, ls.tx_errors, ls.tx_credit_waits, ls.link_downs, ls.link_ups,
                      radio_rx ? radio_rx->size() : size_t(0),
                      radio_rx ? radio_rx->capacity() : size_t(0));
        return std::string(b);
    });
    // `get sys cli`: the USB console bridge (channel 4): lines sent to the
    // consoles, datagrams back, and lines or reply records dropped.
    sys.add_query("cli", [] {
        char b[96];
        std::snprintf(b, sizeof(b), "requests=%" PRIu32 " replies=%" PRIu32 " drops=%" PRIu32,
                      cli_requests.load(), cli_replies.load(), cli_drops.load());
        return std::string(b);
    });
    sys_applet::config sy;
    sy.reactor = apps_reactor_name;
    sy.console = "0.0.0.0:5130";
    if (!sys.configure(sy) || !sys.start()) printf("GROUND_SYS_EXIT rc=1\n");

    start_rc_bridge();
    start_cli_bridge();
    start_csv_bridge();
}

// USB channel 3 "sync": the Android app runs a SynchClient against this
// board's clock, the same reference the rover follows, so it can turn the
// rover's RTP capture stamps into latency. Requests are answered as they
// arrive, under the USB lock; replies wait for the channel's next DATA slot.
constexpr uint16_t usb_synch_channel = 3;
std::deque<bfc::shared_sized_buffer> usb_synch_replies;
// Fed only through answer(): rtt requests, no wire.
krono::SynchServer usb_synch({});

bool answer_usb_synch(const uint8_t *data, size_t len) {
    uint8_t reply[krono::k_response_bytes];
    const size_t n = usb_synch.answer(data, len, reply);
    if (n) {
        // A client waits for one reply at a time; keep the newest few.
        if (usb_synch_replies.size() >= 4) usb_synch_replies.pop_front();
        usb_synch_replies.push_back(bfc::shared_sized_buffer::copy_from(reply, n));
    }
    return true;
}

void register_usb_synch() {
    const esp_err_t err = usb_upstream_register_service(usb_synch_channel, "sync",
        []() -> std::optional<bfc::shared_sized_buffer> {
            if (usb_synch_replies.empty()) return std::nullopt;
            auto reply = std::move(usb_synch_replies.front());
            usb_synch_replies.pop_front();
            return reply;
        },
        answer_usb_synch,
        [] { return true; }, "synch-v1", 64);
    if (err != ESP_OK) printf("GROUND_USB_SYNCH register failed err=0x%x\n", err);
}

// Upstream 3 (rover_sample): MSP v2 frames, one per datagram, passed through
// unchanged. Up: USB channel 2 "msp-rc" and UDP 5120 (bench tools) go to the
// rover. Down: telemetry goes to USB channel 2 and to the last UDP sender
// (for 10 s after it last sent). The rover follows one RC source at a time.
constexpr uint16_t usb_rc_channel = 2;
constexpr const char *rc_udp_console = "0.0.0.0:5120";
std::mutex rc_mu;
std::shared_ptr<winject::core::UpstreamQueue> rc_up;  // set by on_upstream_queue
std::deque<bfc::shared_sized_buffer> usb_rc_down;
std::atomic<uint32_t> rc_up_frames{0}, rc_up_drops{0}, rc_down_frames{0};

std::shared_ptr<winject::core::UpstreamQueue> rc_upstream() {
    std::lock_guard<std::mutex> lock(rc_mu);
    return rc_up;
}

bool rc_send_up(const uint8_t *data, size_t len) {
    auto up = rc_upstream();
    if (up && up->try_send(data, len)) { ++rc_up_frames; return true; }
    ++rc_up_drops;
    return false;
}

void register_usb_rc() {
    const esp_err_t err = usb_upstream_register_service(usb_rc_channel, "msp-rc",
        []() -> std::optional<bfc::shared_sized_buffer> {
            std::lock_guard<std::mutex> lock(rc_mu);
            if (usb_rc_down.empty()) return std::nullopt;
            auto frame = std::move(usb_rc_down.front());
            usb_rc_down.pop_front();
            return frame;
        },
        rc_send_up,
        // MTU: whole MSP v2 frames; rover telemetry is 67 B since the 58 B payload.
        [] { auto up = rc_upstream(); return up && up->connected(); }, "rc-v1", 256);
    if (err != ESP_OK) printf("GROUND_USB_RC register failed err=0x%x\n", err);
}

// The UDP side of the RC bridge, on the app reactor: datagrams on 5120 go up
// (at most max_batch per pass), and telemetry from the rover goes,
// as it arrives, to the last UDP sender (for 10 s after it last sent) and to
// the USB channel. The reactor runs at priority 12, above the old bridge
// thread's 10.
struct rc_peer_s {
    sockaddr_in addr{};
    int64_t until = 0;
};

void start_rc_bridge() {
    using queues = bfc::cv_reactor_circular_lossy_queue_registry<bfc::shared_sized_buffer>;
    auto reactor = bfc::default_reactor_registry::get_instance().get(apps_reactor_name);
    auto to_l3 = queues::get_instance().get(rc_up_queues.names.to_l3);
    auto from_l3 = queues::get_instance().get(rc_up_queues.names.from_l3);
    if (!reactor || !to_l3 || !from_l3) {
        printf("GROUND_RC_BRIDGE no reactor or queues\n");
        return;
    }
    // rc_send_up (USB service, UDP) and the USB channel's ready check use it.
    auto up = std::make_shared<winject::core::UpstreamQueue>(to_l3, from_l3);
    {
        std::lock_guard<std::mutex> lock(rc_mu);
        rc_up = up;
    }
    sockaddr_in addr{};
    const int fd = socket(AF_INET, SOCK_DGRAM, 0);
    if (fd < 0 || !winject::core::parse_host_port(rc_udp_console, &addr) ||
        bind(fd, reinterpret_cast<const sockaddr *>(&addr), sizeof(addr)) != 0) {
        printf("GROUND_RC_BRIDGE cannot bind %s\n", rc_udp_console);
        if (fd >= 0) close(fd);
        return;
    }
    // Reactor thread only.
    auto peer = std::make_shared<rc_peer_s>();
    reactor->add_read_rdy(fd, [fd, peer] {
        uint8_t buf[256];
        for (size_t i = 0; i < max_batch; ++i) {
            sockaddr_in from{};
            socklen_t from_len = sizeof(from);
            const ssize_t n = recvfrom(fd, buf, sizeof(buf), MSG_DONTWAIT,
                                       reinterpret_cast<sockaddr *>(&from), &from_len);
            if (n <= 0) return;
            rc_send_up(buf, size_t(n));
            peer->addr = from;
            peer->until = esp_timer_get_time() + 10000000;
        }
    });
    // Telemetry from the rover, as it arrives (a push wakes the reactor).
    reactor->add_read_rdy(*from_l3, [fd, peer, up] {
        const int64_t now = esp_timer_get_time();
        for (size_t i = 0; i < max_batch; ++i) {
            auto frame = up->receive();
            if (!frame) return;
            ++rc_down_frames;
            if (now < peer->until)
                sendto(fd, frame->data(), frame->size(), 0, reinterpret_cast<const sockaddr *>(&peer->addr),
                       sizeof(peer->addr));
            std::lock_guard<std::mutex> lock(rc_mu);
            // The phone wants the newest telemetry; keep a few.
            if (usb_rc_down.size() >= 8) usb_rc_down.pop_front();
            usb_rc_down.push_back(std::move(*frame));
        }
    });
    from_l3->set_reactor(reactor);
}

// USB channel 4 "cli" (format cli-v1): the Android app's text consoles over
// USB, for a phone that has no IP route to this board. A packet from the phone
// is [u16 port, big-endian][one console line]; the line goes as one datagram
// to this board's 127.0.0.1:<port> (l3 2400, sys 5130, the rover relays 2410 /
// 5092 / 5132, ...). Each datagram back is returned as [u16 source port][text],
// split at the channel MTU. One bridge socket, so a relay that replies to its
// last sender sees the phone as one operator (another client of the same
// relay takes over its replies, as between two UDP operators).
constexpr uint16_t usb_cli_channel = 4;
constexpr uint16_t usb_cli_mtu = 1445;
constexpr size_t usb_cli_max_replies = 32;
std::mutex cli_mu;
std::deque<bfc::shared_sized_buffer> usb_cli_replies;
std::atomic<int> cli_fd{-1};

// USB task, under the USB lock: never blocks.
bool cli_request(const uint8_t *data, size_t len) {
    const int fd = cli_fd.load();
    const uint16_t port = len >= 2 ? uint16_t(data[0] << 8 | data[1]) : 0;
    if (fd < 0 || len < 3 || port == 0) { ++cli_drops; return false; }
    sockaddr_in to{};
    to.sin_family = AF_INET;
    to.sin_port = htons(port);
    to.sin_addr.s_addr = htonl(INADDR_LOOPBACK);
    if (sendto(fd, data + 2, len - 2, MSG_DONTWAIT, reinterpret_cast<const sockaddr *>(&to),
               sizeof(to)) < 0) {
        ++cli_drops;
        return false;
    }
    ++cli_requests;
    return true;
}

void register_usb_cli() {
    const esp_err_t err = usb_upstream_register_service(usb_cli_channel, "cli",
        []() -> std::optional<bfc::shared_sized_buffer> {
            std::lock_guard<std::mutex> lock(cli_mu);
            if (usb_cli_replies.empty()) return std::nullopt;
            auto reply = std::move(usb_cli_replies.front());
            usb_cli_replies.pop_front();
            return reply;
        },
        cli_request,
        [] { return cli_fd.load() >= 0; }, "cli-v1", usb_cli_mtu);
    if (err != ESP_OK) printf("GROUND_USB_CLI register failed err=0x%x\n", err);
}

// The bridge socket on the app reactor: replies from the consoles, as they
// arrive, to the USB channel (the newest usb_cli_max_replies kept).
void start_cli_bridge() {
    auto reactor = bfc::default_reactor_registry::get_instance().get(apps_reactor_name);
    const int fd = socket(AF_INET, SOCK_DGRAM, 0);
    sockaddr_in addr{};
    addr.sin_family = AF_INET;
    addr.sin_addr.s_addr = htonl(INADDR_LOOPBACK);
    if (!reactor || fd < 0 || bind(fd, reinterpret_cast<const sockaddr *>(&addr), sizeof(addr)) != 0) {
        printf("GROUND_CLI_BRIDGE cannot start\n");
        if (fd >= 0) close(fd);
        return;
    }
    // Reactor thread only; console listings can be several kB.
    auto buf = std::make_shared<std::vector<uint8_t>>(8192);
    reactor->add_read_rdy(fd, [fd, buf] {
        uint8_t record[usb_cli_mtu];
        bool any = false;
        for (size_t i = 0; i < max_batch; ++i) {
            sockaddr_in from{};
            socklen_t from_len = sizeof(from);
            const ssize_t n = recvfrom(fd, buf->data(), buf->size(), MSG_DONTWAIT,
                                       reinterpret_cast<sockaddr *>(&from), &from_len);
            if (n < 0) break;
            const uint16_t port = ntohs(from.sin_port);
            record[0] = uint8_t(port >> 8);
            record[1] = uint8_t(port);
            ++cli_replies;
            for (size_t off = 0; off < size_t(n);) {
                const size_t chunk = std::min(size_t(n) - off, sizeof(record) - 2);
                memcpy(record + 2, buf->data() + off, chunk);
                off += chunk;
                std::lock_guard<std::mutex> lock(cli_mu);
                if (usb_cli_replies.size() >= usb_cli_max_replies) {
                    usb_cli_replies.pop_front();
                    ++cli_drops;
                }
                usb_cli_replies.push_back(bfc::shared_sized_buffer::copy_from(record, chunk + 2));
                any = true;
            }
        }
        if (any) usb_upstream_wake();
    });
    cli_fd = fd;
}

// USB channel 6 "csv-log" (format csv-log-v1): the csv-logger lines of this
// board and of the rover, one datagram (one CSV line) per record, newest
// kept, drop-oldest. Receive-only for the phone. The size covers a whole 2 s
// tick's burst (about 16 own lines plus 16 forwarded rover lines, plus
// headers and snapshots), so a tick does not push out the previous one. Rover
// lines come from l3's upstream 12 (csv_rx) and are forwarded unchanged; this
// board's own come from the stats service. Nothing is queued while the phone
// has no channel open: the lines are dropped and counted.
constexpr uint16_t usb_csv_channel = 6;
constexpr uint16_t usb_csv_mtu = 1445;
constexpr size_t usb_csv_max_lines = 128;
std::mutex csv_mu;
std::deque<bfc::shared_sized_buffer> usb_csv_lines;
std::atomic<uint32_t> csv_own_lines{0}, csv_fwd_lines{0}, csv_closed_drops{0}, csv_oversize_drops{0},
    csv_evictions{0};

bool csv_channel_open() { return usb_upstream_channel_open(usb_csv_channel); }

// Any thread. False when the line was not queued (no phone, or too long).
bool csv_push(bfc::shared_sized_buffer line, std::atomic<uint32_t> &counter) {
    if (line.size() == 0 || line.size() > usb_csv_mtu) { ++csv_oversize_drops; return false; }
    if (!csv_channel_open()) { ++csv_closed_drops; return false; }
    {
        std::lock_guard<std::mutex> lock(csv_mu);
        if (usb_csv_lines.size() >= usb_csv_max_lines) {
            usb_csv_lines.pop_front();
            ++csv_evictions;
        }
        usb_csv_lines.push_back(std::move(line));
    }
    ++counter;
    usb_upstream_wake();
    return true;
}

void register_usb_csv() {
    const esp_err_t err = usb_upstream_register_source(usb_csv_channel, "csv-log",
        []() -> std::optional<bfc::shared_sized_buffer> {
            std::lock_guard<std::mutex> lock(csv_mu);
            if (usb_csv_lines.empty()) return std::nullopt;
            auto line = std::move(usb_csv_lines.front());
            usb_csv_lines.pop_front();
            return line;
        },
        [] { return true; }, "csv-log-v1", usb_csv_mtu);
    if (err != ESP_OK) printf("GROUND_USB_CSV register failed err=0x%x\n", err);
}

// Upstream 12 on the app reactor: each datagram from the rover, as it arrives,
// goes to the USB queue unchanged (the rov. prefix keeps it apart from gnd.).
void start_csv_bridge() {
    using queues = bfc::cv_reactor_circular_lossy_queue_registry<bfc::shared_sized_buffer>;
    auto reactor = bfc::default_reactor_registry::get_instance().get(apps_reactor_name);
    auto from_l3 = queues::get_instance().get(csv_up_queues.names.from_l3);
    if (!reactor || !from_l3) {
        printf("GROUND_CSV_BRIDGE no reactor or queue\n");
        return;
    }
    reactor->add_read_rdy(*from_l3, [from_l3] {
        for (size_t i = 0; i < 64; ++i) {
            auto line = from_l3->pop();
            if (!line) return;
            csv_push(std::move(*line), csv_fwd_lines);
        }
    });
    from_l3->set_reactor(reactor);
}

// The stats service (csv-logger streams): this board's counters every 2 s,
// to USB channel 6.
stats_service::service g_stats;

void start_stats(const winject::L3 &l3) {
    stats_service::config cfg;
    cfg.device = "gnd";
    cfg.mtu = usb_csv_mtu;
    cfg.send = [](const uint8_t *data, size_t len) {
        return csv_push(bfc::shared_sized_buffer::copy_from(data, len), csv_own_lines);
    };
    cfg.ready = [] { return csv_channel_open(); };
    cfg.radio_rx_queue = [](size_t *depth, size_t *capacity) {
        if (radio_rx) {
            *depth = radio_rx->size();
            *capacity = radio_rx->capacity();
        }
    };
    g_stats.configure(std::move(cfg));
    // The bridges' counters (this file's own): USB console, RC and csv forwarding.
    auto &bridge = g_stats.add_logger("bridge_stat",
        {"cli_requests", "cli_replies", "cli_drops", "rc_up_frames", "rc_up_drops", "rc_down_frames",
         "link_frames", "csv_own_lines", "csv_fwd_lines", "csv_closed_drops", "csv_oversize_drops",
         "csv_evictions"},
        csv_logger::every_row);
    g_stats.add_sampler([&bridge] {
        bridge.batch_begin();
        bridge.column(0, cli_requests.load());
        bridge.column(1, cli_replies.load());
        bridge.column(2, cli_drops.load());
        bridge.column(3, rc_up_frames.load());
        bridge.column(4, rc_up_drops.load());
        bridge.column(5, rc_down_frames.load());
        bridge.column(6, link_frames.load());
        bridge.column(7, csv_own_lines.load());
        bridge.column(8, csv_fwd_lines.load());
        bridge.column(9, csv_closed_drops.load());
        bridge.column(10, csv_oversize_drops.load());
        bridge.column(11, csv_evictions.load());
        bridge.batch_end();
    });
    if (!g_stats.start(l3)) printf("GROUND_STATS_FAILED\n");
}

// Ground side of the rover -> ground air link, for the phone's OSD (ROVTX
// line): every 500 ms the RSSI of the rover's frames at our C6 (radio_info)
// and l3's receive counters summed over all upstreams (air bytes and frames,
// FEC wire on FEC upstreams; air_gap = frames missing from the upstream
// sequences). Sent as MSP v2 0x4230 on USB channel 2 next to the rover's
// telemetry: rssi:i8 (0 = unknown) link_ms:u32 (this board's monotonic ms at
// the sample) rx_bytes:u32 rx_packets:u32 rx_lost:u32, free-running.
constexpr uint16_t msp_func_ground_link = 0x4230;

bfc::shared_sized_buffer msp_v2_frame(char dir, uint16_t func, const uint8_t *payload, size_t len) {
    std::vector<uint8_t> f;
    f.reserve(9 + len);
    f.insert(f.end(), {uint8_t('$'), uint8_t('X'), uint8_t(dir), 0, uint8_t(func), uint8_t(func >> 8),
                       uint8_t(len), uint8_t(len >> 8)});
    f.insert(f.end(), payload, payload + len);
    uint8_t crc = 0;  // crc8 dvb-s2 over flag .. payload
    for (size_t i = 3; i < f.size(); ++i) {
        crc ^= f[i];
        for (int b = 0; b < 8; ++b) crc = (crc & 0x80) ? uint8_t((crc << 1) ^ 0xd5) : uint8_t(crc << 1);
    }
    f.push_back(crc);
    return bfc::shared_sized_buffer::copy_from(f.data(), f.size());
}

void put32le(uint8_t *p, uint32_t v) {
    for (int i = 0; i < 4; ++i) p[i] = uint8_t(v >> (8 * i));
}

// The video upstream's (1) receive counters, for the vstreamer receiver's link
// reports to the rover and the GROUND_FEC log line.
void sample_video_link(const winject::L3 &l3) {
    auto up = l3.upstreams().get(1);
    if (!up.ok()) return;
    const auto st = up.value.rx_stats();
    if (!st.ok()) return;
    const auto &s = st.value;
    ground_video_link_stats l;
    // Every slot from the air (plain and FEC), before l3's FEC.
    l.packets = s.air_packets;
    l.bytes = s.air_bytes;
    l.gaps = s.air_gap;
    l.fec_recovered = s.fec_recovered;
    l.fec_lost = s.fec_lost;
    l.fec_gap = s.fec_gap;
    l.fec_given_up = s.fec_given_up;
    l.fec_late = s.fec_late;
    l.fec_drops = s.fec_drops;
    l.fec_spread_ms = s.fec_spread_est_ms;
    l.fec_jitter_ms = s.fec_jitter_est_ms;
    ground_video_set_link_stats(l);
}

bool sum_link_rx(const winject::L3 &l3, uint64_t *bytes, uint64_t *packets, uint64_t *lost) {
    auto ups = l3.upstreams().list();
    if (!ups.ok()) return false;
    *bytes = *packets = *lost = 0;
    for (const auto &up : ups.value) {
        const auto st = up.rx_stats();
        if (!st.ok()) continue;
        // Every slot from the air, plain and FEC, before recovery.
        *bytes += st.value.air_bytes;
        *packets += st.value.air_packets;
        *lost += st.value.air_gap;
    }
    return true;
}

// Blocking l3 calls: a thread of its own (PSRAM stack, low priority), never
// l3's or the app reactor.
void start_link_stats_poll(const winject::L3 &l3) {
    esp_pthread_cfg_t prev{};
    const bool had_prev = esp_pthread_get_cfg(&prev) == ESP_OK;
    auto cfg = esp_pthread_get_default_config();
    cfg.stack_size = 4 * 1024;
    cfg.prio = 3;
    cfg.thread_name = "link_stats";
    cfg.stack_alloc_caps = MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT;
    cfg.pin_to_core = 1;
    esp_pthread_set_cfg(&cfg);
    // The video receiver sends a link report every 100 ms: sample its
    // upstream as often, so each report carries fresh link counters.
    cfg.thread_name = "video_link";
    esp_pthread_set_cfg(&cfg);
    std::thread([l3] {
        while (l3.running()) {
            std::this_thread::sleep_for(std::chrono::milliseconds(100));
            sample_video_link(l3);
        }
    }).detach();
    cfg.thread_name = "link_stats";
    esp_pthread_set_cfg(&cfg);
    std::thread([l3] {
        int8_t rssi = 0;
        int64_t rssi_us = INT64_MIN / 2;
        while (l3.running()) {
            std::this_thread::sleep_for(std::chrono::milliseconds(500));
            uint64_t bytes = 0, packets = 0, lost = 0;
            if (!sum_link_rx(l3, &bytes, &packets, &lost)) continue;
            const int64_t now = esp_timer_get_time();
            uint8_t p[17];
            p[0] = uint8_t(now - rssi_us < 2000000 ? rssi : 0);
            put32le(p + 1, uint32_t(now / 1000));
            put32le(p + 5, uint32_t(bytes));
            put32le(p + 9, uint32_t(packets));
            put32le(p + 13, uint32_t(lost));
            auto frame = msp_v2_frame('>', msp_func_ground_link, p, sizeof(p));
            {
                std::lock_guard<std::mutex> lock(rc_mu);
                if (usb_rc_down.size() >= 8) usb_rc_down.pop_front();
                usb_rc_down.push_back(std::move(frame));
            }
            ++link_frames;
            // After the sample: radio_info is an m-plane round trip to the C6.
            auto radio = l3.radios().get();
            if (!radio.ok()) continue;
            const auto info = radio.value.info(std::chrono::milliseconds(300));
            if (info.ok() && info.value.rssi) {
                rssi = *info.value.rssi;
                rssi_us = esp_timer_get_time();
            }
        }
    }).detach();
    if (had_prev) esp_pthread_set_cfg(&prev);
    else {
        const auto def = esp_pthread_get_default_config();
        esp_pthread_set_cfg(&def);
    }
}

void start_radio_queues() {
    radio_tx = std::make_shared<winject::core::ReactiveLossyQueue>();
    radio_rx = std::make_shared<winject::core::ReactiveLossyQueue>();
    radio_tx->set_capacity(256);
    radio_rx->set_capacity(256);
    radio_reactor = std::make_shared<bfc::cv_reactor<>>();
    // l3's FEC for the video (upstream 1, L3-owned queue) decodes on this
    // reactor: check the PIE kernel against the table path there first (its
    // first use may bind the task to its core). A mismatch turns PIE off.
    radio_reactor->wake_up([] {
        for (int rows : {1, 2, 10}) {
            int64_t fast_us = 0, table_us = 0;
            const int bad = winject::fec::rs_encode_selftest(21, rows, 1403, 2,
                [] { return int64_t(esp_timer_get_time()); }, &fast_us, &table_us);
            printf("GROUND_RS_SELFTEST rows=%d mismatches=%d backend=%s fast_us=%lld table_us=%lld\n",
                rows, bad, winject::fec::rs_encode_scalar_impl(), (long long)fast_us,
                (long long)table_us);
        }
    });
    using Registry = bfc::cv_reactor_circular_lossy_queue_registry<bfc::shared_sized_buffer>;
    ESP_ERROR_CHECK(Registry::get_instance().add(radio_tx_name, radio_tx) &&
                    Registry::get_instance().add(radio_rx_name, radio_rx) &&
                    bfc::cv_reactor_registry::get_instance().add(radio_reactor_name, radio_reactor)
                    ? ESP_OK : ESP_FAIL);
    auto cfg = esp_pthread_get_default_config();
    cfg.stack_size = 32768;
    cfg.prio = 14;
    cfg.pin_to_core = 0;
    cfg.thread_name = "ground_radio";
    ESP_ERROR_CHECK(esp_pthread_set_cfg(&cfg));
    pthread_t thread;
    ESP_ERROR_CHECK(pthread_create(&thread, nullptr, run_radio_reactor, nullptr) == 0 ? ESP_OK : ESP_FAIL);
    pthread_detach(thread);
}
}


// The ground's CLOCK_REALTIME is the rover's sync reference (krono synch), so
// it follows the GS host's chrony (the opi5, which decodes the video): rover
// capture stamps then compare directly with the decoder's clock. Smooth mode
// steps the first sync and slews after; lwIP does not compensate round
// trip, so it sits one LAN one-way delay off.
constexpr const char *sntp_server = "192.168.253.106";
constexpr uint32_t sntp_interval_ms = 16000; // RFC 4330 floor is 15 s.

static void on_sntp_sync(struct timeval *tv)
{
    printf("GROUND_SNTP synced server=%s time=%lld.%06ld\n", sntp_server,
           static_cast<long long>(tv->tv_sec), static_cast<long>(tv->tv_usec));
}

static void start_sntp(void)
{
    static bool started = false;
    if (started) return;
    started = true;
    esp_sntp_config_t cfg = ESP_NETIF_SNTP_DEFAULT_CONFIG(sntp_server);
    cfg.smooth_sync = true;
    cfg.sync_cb = on_sntp_sync;
    sntp_set_sync_interval(sntp_interval_ms);
    if (esp_netif_sntp_init(&cfg) != ESP_OK) {
        printf("GROUND_SNTP init failed\n");
    }
}

#define ETH_PHY_ADDR 1
#define ETH_PHY_RESET_GPIO 51

static void on_got_ip(void *arg, esp_event_base_t base, int32_t id, void *data)
{
    if (id == IP_EVENT_ETH_LOST_IP) { ground_video_set_ethernet(0); return; }
    const auto *ev = static_cast<const ip_event_got_ip_t *>(data);
    ground_video_set_ethernet(ev->ip_info.ip.addr);
    printf("GROUND_IP ip=" IPSTR "\n", IP2STR(&ev->ip_info.ip));
    start_sntp();
    fflush(stdout);
}

static void on_eth(void *arg, esp_event_base_t base, int32_t id, void *data)
{
    if (id == ETHERNET_EVENT_CONNECTED)
    {
        ESP_LOGI(TAG, "Ethernet link up");
    }
    else if (id == ETHERNET_EVENT_DISCONNECTED)
    {
        ground_video_set_ethernet(0);
        ESP_LOGW(TAG, "Ethernet link down");
    }
}

static esp_err_t start_ethernet(void)
{
    esp_netif_config_t netif_cfg = ESP_NETIF_DEFAULT_ETH();
    esp_netif_t *netif = esp_netif_new(&netif_cfg);
    esp_netif_set_hostname(netif, "rover-ground-radio");

    eth_mac_config_t mac_cfg = ETH_MAC_DEFAULT_CONFIG();
    eth_esp32_emac_config_t emac_cfg = ETH_ESP32_EMAC_DEFAULT_CONFIG();
    eth_phy_config_t phy_cfg = ETH_PHY_DEFAULT_CONFIG();
    phy_cfg.phy_addr = ETH_PHY_ADDR;
    phy_cfg.reset_gpio_num = ETH_PHY_RESET_GPIO;
    esp_eth_mac_t *mac = esp_eth_mac_new_esp32(&emac_cfg, &mac_cfg);
    esp_eth_phy_t *phy = esp_eth_phy_new_ip101(&phy_cfg);
    esp_eth_config_t eth_cfg = ETH_DEFAULT_CONFIG(mac, phy);
    esp_eth_handle_t eth = NULL;
    esp_err_t err = esp_eth_driver_install(&eth_cfg, &eth);
    if (err != ESP_OK)
    {
        return err;
    }
    esp_netif_attach(netif, esp_eth_new_netif_glue(eth));
    esp_event_handler_register(ETH_EVENT, ESP_EVENT_ANY_ID, on_eth, NULL);
    esp_event_handler_register(IP_EVENT, IP_EVENT_ETH_GOT_IP, on_got_ip, NULL);
    esp_event_handler_register(IP_EVENT, IP_EVENT_ETH_LOST_IP, on_got_ip, NULL);
    return esp_eth_start(eth);
}

static void *l3_main(void *)
{
    winject::Config cfg;
    // Long-range boot default; the rover's config/winject.conf boots on the same channel.
    cfg.channel = 14;
    cfg.modulation = "CCK_11M_L";
    cfg.power_dbm = 20;  // asks for the C6 maximum; it applies 12 dBm on CCK_11M_L
    cfg.domain = 0xB00B;
    cfg.stats_sec = 10;
    cfg.radio_device.mplane.sin_family = AF_INET;
    cfg.radio_device.mplane.sin_port = htons(22);
    cfg.radio_device.mplane.sin_addr.s_addr = htonl(INADDR_LOOPBACK);
    cfg.radio_device.dplane = cfg.radio_device.mplane;
    cfg.radio_device.dplane.sin_port = htons(9000);
    cfg.radio_device.dplane_tx = radio_tx_name;
    cfg.radio_device.dplane_rx = radio_rx_name;
    cfg.radio_device.reactor = radio_reactor_name;
    cfg.radio_device.fcs = winject::core::RadioFcsConfig::signal;
    // Reachable over Ethernet for lur/lut during tests; no authentication.
    cfg.console_in = "0.0.0.0:2400";
    winject::core::UpstreamConfig synch;
    synch.index = 0; // Rover upstream 0 with the buses swapped.
    synch.mode = winject::core::UpstreamMode::queue;
    synch.bus_tx = 0xa1;
    synch.bus_rx = 0xb2;
    synch.endpoint.rx = synch_up.names.to_l3;
    synch.endpoint.tx = synch_up.names.from_l3;
    synch.reactor = radio_reactor_name;
    synch.scheduler_budget = 256;
    synch.fec_type = winject::core::FecType::none; // A lost exchange is a timeout.
    cfg.upstreams.push_back(synch);
    winject::core::UpstreamConfig video;
    video.index = 1; // USB ID is independently 0.
    video.mode = winject::core::UpstreamMode::queue;
    video.bus_tx = 0xd4;
    video.bus_rx = 0xc3;
    video.rx_queue_capacity = 256;
    video.scheduler_budget = 4096;
    // l3 decodes the rover's video (6/12, 50 ms spread) from the shard headers,
    // whatever is set here: this k/n only protects this side's link reports.
    // 6/8 keeps the uplink small. FEC must stay on, or air_rx_fec_unexpected counts.
    video.fec_type = winject::core::FecType::RsBlockErasure;
    video.fec_k = 6;
    video.fec_n = 8;
    video.fec_timeout_ms = 20;
    video.fec_spread_ms = 4;
    cfg.upstreams.push_back(video);
    // Every upstream but video (its own 6/8), clock sync (0), bwtest (2) and udpfs (11) carries
    // RS 2/5: data goes out at once, three parity shards follow, a short block
    // is flushed after 20 ms. The rover's config/winject.conf matches.
    const auto control_fec = [](winject::core::UpstreamConfig &u)
    {
        u.fec_type = winject::core::FecType::RsBlockErasure;
        u.fec_k = 2;
        u.fec_n = 5;
        u.fec_timeout_ms = 20;
    };
    winject::core::UpstreamConfig bwtest;
    bwtest.index = 2; // Rover upstream 2 with the buses swapped.
    bwtest.mode = winject::core::UpstreamMode::queue;
    bwtest.bus_tx = 0xe5;
    bwtest.bus_rx = 0xf6;
    bwtest.endpoint.rx = bwtest_up.names.to_l3;
    bwtest.endpoint.tx = bwtest_up.names.from_l3;
    bwtest.reactor = radio_reactor_name;
    bwtest.scheduler_budget = 4096;
    bwtest.fec_type = winject::core::FecType::none; // Clean loss counts.
    cfg.upstreams.push_back(bwtest);
    winject::core::UpstreamConfig rover_rc;
    rover_rc.index = 3; // Rover upstream 3 (rover_sample) with the buses swapped.
    rover_rc.mode = winject::core::UpstreamMode::queue;
    rover_rc.bus_tx = 0x28;
    rover_rc.bus_rx = 0x17;
    rover_rc.endpoint.rx = rc_up_queues.names.to_l3;
    rover_rc.endpoint.tx = rc_up_queues.names.from_l3;
    rover_rc.reactor = radio_reactor_name;
    rover_rc.scheduler_budget = 256;
    control_fec(rover_rc);
    cfg.upstreams.push_back(rover_rc);
    // Upstream 4: the rover's L3 m-plane. UDP server mode: an operator sends
    // console requests to 2410 and gets the rover's replies back on the same
    // socket. Replies go to the last sender, so one operator at a time.
    // Buses are the rover's (tx 6a / rx a6) with the ends swapped.
    winject::core::UpstreamConfig rover_mplane;
    rover_mplane.index = 4;
    rover_mplane.mode = winject::core::UpstreamMode::udp_server;
    rover_mplane.endpoint.rx = "0.0.0.0:2410";
    rover_mplane.bus_tx = 0xa6;
    rover_mplane.bus_rx = 0x6a;
    rover_mplane.rx_queue_capacity = 16;
    rover_mplane.scheduler_budget = 256;
    control_fec(rover_mplane);
    cfg.upstreams.push_back(rover_mplane);
    // Upstream 5: the rover C6 radio m-plane. The rover's static UDP upstream
    // forwards this to its local proxy on port 22. That proxy routes replies
    // per request tag, so the rover's local L3 can use port 22 at the same
    // time. There is no authentication; radio control and reset are exposed.
    winject::core::UpstreamConfig rover_radio_mplane;
    rover_radio_mplane.index = 5;
    rover_radio_mplane.mode = winject::core::UpstreamMode::udp_server;
    rover_radio_mplane.endpoint.rx = "0.0.0.0:2420";
    rover_radio_mplane.bus_tx = 0xc7;
    rover_radio_mplane.bus_rx = 0x7c;
    rover_radio_mplane.rx_queue_capacity = 16;
    rover_radio_mplane.scheduler_budget = 256;
    control_fec(rover_radio_mplane);
    cfg.upstreams.push_back(rover_radio_mplane);
    // Upstream 6: the rover vstreamer m-plane. This board's receiver m-plane
    // already owns UDP 5090, so an operator uses 5092 for the rover. The
    // rover's static UDP upstream forwards requests to its local port 5090.
    // There is no authentication; video settings are exposed over the air.
    winject::core::UpstreamConfig rover_video_mplane;
    rover_video_mplane.index = 6;
    rover_video_mplane.mode = winject::core::UpstreamMode::udp_server;
    rover_video_mplane.endpoint.rx = "0.0.0.0:5092";
    rover_video_mplane.bus_tx = 0xd8;
    rover_video_mplane.bus_rx = 0x8d;
    rover_video_mplane.rx_queue_capacity = 16;
    rover_video_mplane.scheduler_budget = 256;
    control_fec(rover_video_mplane);
    cfg.upstreams.push_back(rover_video_mplane);
    // Upstreams 7-9, like 4-6: UDP servers that reply to the last sender, one
    // operator at a time. 7 and 8 are the rover tester's and clock-sync
    // client's m-planes (their console commands, served directly on the
    // rover's upstream), here on 5102 / 5112 since this board's own consoles
    // use 5100 / 5110. 9 is the rover's udp_ota (its app, its C6 and config
    // files; the rover forwards it to its UDP 3232): run the SDIO proxy's
    // tools/udp_ota.py against this board's UDP 2430 (this board's own
    // udp_ota is on 3232); the tool also retransmits. No authentication:
    // bandwidth tests, the rover's sync mode, its firmware and config are
    // exposed over the air.
    struct rover_mplane_s { size_t index; const char *rx; uint8_t bus_tx, bus_rx; size_t queue, budget; };
    for (const auto &m : {rover_mplane_s{7, "0.0.0.0:5102", 0xb4, 0x4b, 16, 256},
                          rover_mplane_s{8, "0.0.0.0:5112", 0xc5, 0x5c, 16, 256},
                          rover_mplane_s{9, "0.0.0.0:2430", 0xe9, 0x9e, 64, 4096},
                          // 10: the rover's system applet (get sys cpu / heap / stack / ...);
                          // its console is UDP 5130 on the rover, this board's relay 5132.
                          rover_mplane_s{10, "0.0.0.0:5132", 0xf3, 0x3f, 16, 256},
                          // 11: the rover's files (udpfs, FlyingComputer2/udpfs), as root on
                          // its /sdcard and /winject; the udpfs tool (or the phone, over the
                          // USB cli channel to 127.0.0.1:2440) is the client. No FEC below.
                          rover_mplane_s{11, "0.0.0.0:2440", 0xb1, 0x1b, 64, 4096}}) {
        winject::core::UpstreamConfig u;
        u.index = m.index;
        u.mode = winject::core::UpstreamMode::udp_server;
        u.endpoint.rx = m.rx;
        u.bus_tx = m.bus_tx;
        u.bus_rx = m.bus_rx;
        u.rx_queue_capacity = m.queue;
        u.scheduler_budget = m.budget;
        // udpfs: every request is safe to resend and the client resends, so no
        // FEC; RS 2/5 would cost bulk transfers 2.5x the airtime.
        if (m.index != 11) control_fec(u);
        cfg.upstreams.push_back(u);
    }
    // Upstream 12: the rover's csv-logger lines (stats_service on the rover), RS 6/18
    // as on the rover (buses the other way round: rover tx 2d / rx d2). Queue mode:
    // each datagram lands in csv_rx and start_csv_bridge forwards it to USB channel
    // 6. This board sends nothing on it.
    winject::core::UpstreamConfig rover_csv;
    rover_csv.index = 12;
    rover_csv.mode = winject::core::UpstreamMode::queue;
    rover_csv.bus_tx = 0xd2;
    rover_csv.bus_rx = 0x2d;
    rover_csv.endpoint.rx = csv_up_queues.names.to_l3;
    rover_csv.endpoint.tx = csv_up_queues.names.from_l3;
    rover_csv.reactor = radio_reactor_name;
    rover_csv.scheduler_budget = 256;
    rover_csv.rx_queue_capacity = 128;
    rover_csv.fec_type = winject::core::FecType::RsBlockErasure;
    rover_csv.fec_k = 6;
    rover_csv.fec_n = 18;
    rover_csv.fec_timeout_ms = 100;
    cfg.upstreams.push_back(rover_csv);
    cfg.on_upstream_queue = [](size_t index, std::shared_ptr<winject::core::UpstreamQueue> up)
    {
        if (index == 1)
        {
            ESP_ERROR_CHECK(ground_video_start(std::move(up)));
            ESP_ERROR_CHECK(usb_upstream_start());
            printf("GROUND_READY usb=v2 video=0 msp_displayport=1:tba msp_rc_telemetry=2 sync=3 cli=4 csv_log=6\n");
        }
    };
    // l3's UDP console, on the app reactor like l3 itself.
    winject::l3::console::Service console;
    auto started = [&](const winject::L3& l3)
    {
        start_link_stats_poll(l3);
        start_stats(l3);
        if (!cfg.console_in.empty())
        {
            const winject::Status s =
                console.start(l3, cfg.console_in, apps_reactor_name);
            if (!s.ok())
            {
                printf("L3_CONSOLE_FAILED %s\n", s.error.c_str());
            }
        }
    };
    // No threads of l3's own: its reactor, timers and console run on the app
    // reactor ("apps", core 1, priority 12), and its upstream data path on the
    // ground radio reactor ("ground-radio", core 0, priority 14, where the
    // radio queues it serves live). At the default priority 5 the upstream
    // reactor evicted ~10% of the video RX queue at 10 Mbit/s, counted as air
    // gaps: whatever runs it must stay at 14.
    const int rc = winject::L3::run(cfg, started, {},
                                    winject::L3::Reactors{apps_reactor_name, radio_reactor_name});
    console.stop();
    printf("GROUND_L3_EXIT rc=%d\n", rc);
    return nullptr;
}

extern "C" void app_main(void)

{
    esp_err_t err = nvs_flash_init();
    if (err == ESP_ERR_NVS_NO_FREE_PAGES || err == ESP_ERR_NVS_NEW_VERSION_FOUND)
    {
        nvs_flash_erase();
        nvs_flash_init();
    }
    // The csv-logger boot number (an NVS counter), before any logger exists.
    printf("GROUND_BOOT number=%u\n", (unsigned)stats_service::next_boot_number());
    ESP_ERROR_CHECK(esp_netif_init());
    ESP_ERROR_CHECK(esp_event_loop_create_default());

    err = start_ethernet();
    if (err != ESP_OK)
    {
        ESP_LOGE(TAG, "Ethernet: %s", esp_err_to_name(err));
    }

    apps_reactor = std::make_shared<bfc::default_reactor<>>();
    if (!bfc::default_reactor_registry::get_instance().add(apps_reactor_name, apps_reactor))
        printf("GROUND_APPS_REACTOR_FAILED\n");

    start_radio_queues();
    using queues = bfc::cv_reactor_circular_lossy_queue_registry<bfc::shared_sized_buffer>;
    for (const app_upstream *u : {&synch_up, &bwtest_up, &rc_up_queues, &csv_up_queues}) {
        for (const std::string *name : {&u->names.to_l3, &u->names.from_l3}) {
            auto q = std::make_shared<winject::core::ReactiveLossyQueue>();
            q->set_capacity(u->capacity);
            ESP_ERROR_CHECK(queues::get_instance().add(*name, q) ? ESP_OK : ESP_FAIL);
        }
    }
    // Callbacks first (registration is not thread-safe), then the thread.
    start_applets();
    {
        esp_pthread_cfg_t prev{};
        const bool had_prev = esp_pthread_get_cfg(&prev) == ESP_OK;
        auto cfg = esp_pthread_get_default_config();
        // 16 KB as on the rover: l3's reactor, timers and console run here
        // too (they had a 32 KB thread of their own before).
        cfg.stack_size = 16 * 1024;
        cfg.prio = 12;
        cfg.thread_name = "apps";
        cfg.stack_alloc_caps = MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT;
        // Pinned: unpinned, the RISC-V port pins a task to the core it is on
        // when it first uses the FPU (the rover's reactor was starved on core
        // 0 that way). Core 1 is the one with room (IDLE1 ~85%).
        cfg.pin_to_core = 1;
        esp_pthread_set_cfg(&cfg);
        std::thread([r = apps_reactor] { r->run(); }).detach();
        if (had_prev) esp_pthread_set_cfg(&prev);
        else {
            const auto def = esp_pthread_get_default_config();
            esp_pthread_set_cfg(&def);
        }
    }
    register_usb_synch();
    register_usb_rc();
    register_usb_cli();
    register_usb_csv();
    winject_proxy_config_t cfg = WINJECT_PROXY_CONFIG_DEFAULT();
    cfg.dplane_tx_queue = radio_tx_name;
    cfg.dplane_rx_queue = radio_rx_name;
    cfg.dplane_reactor = radio_reactor_name;
    // The SDIO receive task (priority 20) on core 1: unpinned it took ~43% of
    // core 0 at 22 Mbit/s, starving the ground-radio reactor (core 0,
    // priority 14) that drains radio_rx, which then evicted ~200 frames/s.
    cfg.link.rx_task_core = 1;
    err = winject_proxy_start(&cfg);
    if (err != ESP_OK)
    {
        printf("GROUND_FAILED err=0x%x\n", err);
        return;
    }
    // The thread L3::run blocks on and runs l3's callbacks (apply, started,
    // Done, posts) on. Pinned like the app reactor: unpinned, the RISC-V port
    // pins a task to the core it first uses the FPU on.
    auto pthread_cfg = esp_pthread_get_default_config();
    pthread_cfg.stack_size = 16 * 1024;
    pthread_cfg.prio = 12;
    pthread_cfg.pin_to_core = 1;
    pthread_cfg.thread_name = "ground_l3";
    pthread_cfg.stack_alloc_caps = MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT;
    ESP_ERROR_CHECK(esp_pthread_set_cfg(&pthread_cfg));
    pthread_t l3;
    if (pthread_create(&l3, nullptr, l3_main, nullptr) != 0)
    {
        ESP_LOGE(TAG, "Cannot start L3");
        return;
    }
    pthread_detach(l3);
    fflush(stdout);

    // Periodic counters on the console.
    for (;;)
    {
        vTaskDelay(pdMS_TO_TICKS(10000));
        winject_proxy_stats_t ps;
        sdio_link_host_stats_t ls;
        winject_proxy_get_stats(&ps);
        usb_upstream_log_stats();
        printf("GROUND_RC up=%" PRIu32 " up_drop=%" PRIu32 " down=%" PRIu32 " link=%" PRIu32 "\n",
               rc_up_frames.load(), rc_up_drops.load(), rc_down_frames.load(), link_frames.load());
        const auto us = usb_synch.stats();
        printf("GROUND_USB_SYNCH requests=%llu replies=%llu bad=%llu\n",
               (unsigned long long)us.requests, (unsigned long long)us.replies,
               (unsigned long long)us.bad);
        print_cpu();
        ground_video_log_stats();
        printf("GROUND_HEAP internal=%u internal_largest=%u psram=%u\n",
               unsigned(heap_caps_get_free_size(MALLOC_CAP_INTERNAL)),
               unsigned(heap_caps_get_largest_free_block(MALLOC_CAP_INTERNAL)),
               unsigned(heap_caps_get_free_size(MALLOC_CAP_SPIRAM)));
        sdio_link_host_get_stats(&ls);
        printf("GROUND_PROXY_STATS mreq=%" PRIu32 " mrep=%" PRIu32 " mdrop=%" PRIu32
               " ddown=%" PRIu32 " ddown_drop=%" PRIu32 " dup=%" PRIu32 " dup_nopeer=%" PRIu32
               " dup_fail=%" PRIu32 " dup_evict=%" PRIu32 " link_rx_bad=%" PRIu32
               " link_rx_err=%" PRIu32 " link_tx_err=%" PRIu32 " link_downs=%" PRIu32
               " link_ups=%" PRIu32 "\n",
               ps.mplane_requests, ps.mplane_replies, ps.mplane_dropped, ps.dplane_down,
               ps.dplane_down_dropped, ps.dplane_up, ps.dplane_up_no_peer, ps.dplane_up_failed,
               ps.dplane_up_evicted, ls.rx_bad, ls.rx_errors, ls.tx_errors, ls.link_downs,
               ls.link_ups);
        fflush(stdout);
    }
}
