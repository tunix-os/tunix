#include "transactions.hpp"
#include "screen.hpp"
#include "../input/link.hpp"
#include <tunix/terminal_service.h>
#include <tunix/terminal_direct.h>
#include <tunix/terminal_settings.hpp>
#include "../../libc/wait_internal.hpp"
#include <tunix/service.h>
#include <errno.h>
#include <unistd.h>
#include <string.h>

namespace {
terminal_service::Transactions terminal;
bool tostop = false;
// Serial framing has no physical effect on this keyboard/display endpoint.
// Preserve accepted virtual-console settings for tcgetattr round trips.
uint32_t control_flags = TU_CS8 | TU_CREAD | TU_CLOCAL;
uint32_t input_speed = 38400, output_speed = 38400;
constinit terminal_service::Screen screen;

bool drain() {
    tunix_terminal_message message{};
    while ((message.size = terminal.output(message.data, sizeof(message.data)))) {
        screen.feed(message.data, message.size);
        if (tunix_terminal_service(TU_TERMINAL_EMIT, &message) < 0 ||
            !terminal.consume_output(message.size))
            return false;
    }
    static unsigned last_cursor = 2001;
    bool painted = false;
    for (unsigned row = 0; row < 25; ++row) {
        if (!screen.dirty[row])
            continue;
        message = {};
        message.argument = row * 80;
        message.size = 160;
        message.token = screen.visible ? screen.row * 80 + screen.column : 2000;
        memcpy(message.data, screen.cells + row * 80, 160);
        long result;
        for (unsigned retry = 0; retry < 8; ++retry) {
            result = tunix_terminal_service(TU_TERMINAL_CELLS, &message);
            if (result != -1 || errno != EAGAIN)
                break;
        }
        if (result < 0)
            return false;
        screen.dirty[row] = false;
        painted = true;
    }
    message = {};
    message.token = screen.visible ? screen.row * 80 + screen.column : 2000;
    if (!painted && message.token != last_cursor &&
        tunix_terminal_service(TU_TERMINAL_CELLS, &message) < 0)
        return false;
    last_cursor = message.token;
    return true;
}

struct Direct {
    uint64_t identity = 0;
    const tunix_terminal_control_page* control = nullptr;
    const tunix_terminal_request_page* request = nullptr;
    tunix_terminal_response_page* response = nullptr;
    uint32_t seen = 0;
    uint64_t read_token = 0, read_deadline = 0;
};

Direct clients[32];

long attach(const tunix_terminal_message& message) {
    if (!message.token || message.size != sizeof(tunix_terminal_attachment))
        return -TU_EINVAL;
    tunix_terminal_attachment addresses;
    memcpy(&addresses, message.data, sizeof(addresses));
    if (!addresses.control || !addresses.request || !addresses.response ||
        ((addresses.control | addresses.request | addresses.response) & 4095))
        return -TU_EINVAL;
    for (const auto& client : clients)
        if (client.identity == message.token)
            return -TU_EINVAL;
    for (auto& client : clients)
        if (!client.identity) {
            client.identity = message.token;
            client.control =
                reinterpret_cast<const tunix_terminal_control_page*>(addresses.control);
            client.request =
                reinterpret_cast<const tunix_terminal_request_page*>(addresses.request);
            client.response = reinterpret_cast<tunix_terminal_response_page*>(addresses.response);
            return 0;
        }
    return -TU_EAGAIN;
}

tunix_termios exported();

uint64_t now() {
    timespec time{};
    if (clock_gettime(CLOCK_MONOTONIC, &time))
        _exit(7);
    return uint64_t(time.tv_sec) * 1000000000 + time.tv_nsec;
}

bool direct_work(bool& progress) {
    progress = false;
    for (auto& client : clients) {
        if (!client.identity)
            continue;
        if (client.read_token && now() >= client.read_deadline) {
            // An exposed delivery has an uncertain outcome. Releasing its
            // credit consumes the snapshot, never replaying it to another reader.
            terminal.detach(client.identity);
            client.read_token = 0;
            progress = true;
        }
        if (!__atomic_load_n(&client.control->open, __ATOMIC_ACQUIRE))
            continue;
        const auto sequence = __atomic_load_n(&client.request->sequence, __ATOMIC_ACQUIRE);
        if (!sequence || sequence <= client.seen)
            continue;
        const auto operation = __atomic_load_n(&client.request->operation, __ATOMIC_RELAXED);
        const auto size = __atomic_load_n(&client.request->size, __ATOMIC_RELAXED);
        uint8_t data[TU_TERMINAL_TRANSFER];
        if (size <= sizeof(data))
            memcpy(data, client.request->data, size);
        // A hostile producer can mutate its own request, never bounds or private
        // service state. Only a local checked snapshot reaches the discipline.
        if (__atomic_load_n(&client.request->sequence, __ATOMIC_ACQUIRE) != sequence)
            continue;
        client.seen = sequence;
        progress = true;
        long result = -TU_EINVAL;
        client.response->token = 0;
        client.response->argument = 0;
        if (operation == TU_TERMINAL_WRITE && size <= sizeof(data) &&
            (client.control->rights & TU_RIGHT_WRITE)) {
            result = long(terminal.write(data, size));
        } else if (operation == TU_TERMINAL_READ && size <= sizeof(data) &&
                   (client.control->rights & TU_RIGHT_READ)) {
            const auto delivery = terminal.begin_read(client.identity, size);
            if (delivery.status != terminal_service::Transactions::Status::ready)
                result = -TU_EAGAIN;
            else if (!terminal.expose_read(client.identity, delivery.id))
                return false;
            else {
                client.read_token = delivery.id;
                client.read_deadline = now() + 5000000000ull;
                client.response->token = delivery.id;
                client.response->argument = delivery.idle;
                memcpy(client.response->data, delivery.data, delivery.bytes);
                result = long(delivery.bytes);
            }
        } else if (operation == TU_TERMINAL_ACK) {
            const auto token = __atomic_load_n(&client.request->token, __ATOMIC_RELAXED);
            const auto delivered = __atomic_load_n(&client.request->argument, __ATOMIC_RELAXED);
            if (delivered <= 1 && client.read_token == token &&
                terminal.finish_read(client.identity, token, delivered != 0)) {
                client.read_token = 0;
                result = 0;
            }
        }
        if (!drain())
            return false;
        client.response->result = result;
        client.response->size = result > 0 ? unsigned(result) : 0;
        __atomic_store_n(&client.response->sequence, sequence, __ATOMIC_RELEASE);
        // Publish before testing waiter: arming a park cannot miss completion.
        if (__atomic_load_n(&client.control->waiter, __ATOMIC_ACQUIRE)) {
            tunix_terminal_message wake{};
            wake.token = client.identity;
            if (tunix_terminal_service(TU_TERMINAL_WAKE, &wake) < 0)
                return false;
        }
    }
    if (progress) {
        tunix_terminal_message state{};
        state.readable = terminal.readable();
        state.settings = exported();
        if (tunix_terminal_service(TU_TERMINAL_REPLY, &state))
            return false;
    }
    return true;
}

void brief_idle() {
    for (const auto& client : clients)
        if (client.identity) {
            auto* sequence = const_cast<uint32_t*>(&client.request->sequence);
            tunix::sync::brief_wait(sequence, __atomic_load_n(sequence, __ATOMIC_ACQUIRE));
            return;
        }
}

tunix_termios exported() {
    const auto& s = terminal.settings();
    tunix_termios t{};
    t.c_iflag = (s.cr_to_nl ? TU_ICRNL : 0) | (s.ignore_cr ? TU_IGNCR : 0) |
                (s.nl_to_cr ? TU_INLCR : 0) | (s.strip ? TU_ISTRIP : 0);
    t.c_cflag = control_flags;
    t.c_ispeed = input_speed;
    t.c_ospeed = output_speed;
    t.c_oflag = (s.output_post ? TU_OPOST : 0) | (s.nl_to_crnl ? TU_ONLCR : 0);
    t.c_lflag = (s.canonical ? TU_ICANON : 0) | (s.echo ? TU_ECHO : 0) |
                (s.erase_echo ? TU_ECHOE : 0) | (s.kill_echo ? TU_ECHOK : 0) |
                (s.echo_newline ? TU_ECHONL : 0) | (s.signals ? TU_ISIG : 0) |
                (s.no_flush ? TU_NOFLSH : 0) | (tostop ? TU_TOSTOP : 0) |
                (s.extensions ? TU_IEXTEN : 0) | (s.echo_control ? TU_ECHOCTL : 0);
    t.c_cc[TU_VINTR] = s.interrupt;
    t.c_cc[TU_VQUIT] = s.quit;
    t.c_cc[TU_VSUSP] = s.suspend;
    t.c_cc[TU_VEOF] = s.eof;
    t.c_cc[TU_VERASE] = s.erase;
    t.c_cc[TU_VKILL] = s.kill;
    t.c_cc[TU_VEOL] = s.eol;
    t.c_cc[TU_VMIN] = s.minimum;
    t.c_cc[TU_VLNEXT] = s.literal_next;
    return t;
}

bool input_byte(uint8_t byte) {
    const auto result = terminal.input(byte);
    if (result.signal != terminal_service::Signal::none) {
        tunix_terminal_message signal{};
        signal.argument = result.signal == terminal_service::Signal::interrupt ? TU_SIGINT
                        : result.signal == terminal_service::Signal::quit ? TU_SIGQUIT : TU_SIGTSTP;
        if (tunix_terminal_service(TU_TERMINAL_SIGNAL, &signal) < 0) return false;
    }
    if (result.result == terminal_service::Result::backpressure) {
        if (!drain()) return false;
        if (terminal.input(byte).result != terminal_service::Result::accepted) terminal.lost_input();
    }
    return true;
}
input::Link input_link;
uint32_t input_lost = 0;
bool input_open = false;
bool input_work(bool& progress) {
    if (!input_link.connect()) return false;
    const bool open = input_link.open();
    if (open != input_open) { terminal.lost_input(); input_open = open; input_lost = 0; }
    if (!open) return true;
    const auto* producer = input_link.producer;
    auto* consumer = input_link.consumer;
    const auto tail = __atomic_load_n(&producer->tail, __ATOMIC_ACQUIRE);
    auto head = __atomic_load_n(&consumer->head, __ATOMIC_RELAXED);
    const auto lost = __atomic_load_n(&producer->lost, __ATOMIC_ACQUIRE);
    if (tail - head > TU_INPUT_RING_CAPACITY) return false;
    if (lost != input_lost) {
        input_lost = lost;
        terminal.lost_input();
        head = tail;
        progress = true;
    }
    while (head != tail) {
        tunix_input_ring_record record{};
        memcpy(&record, &producer->records[head % TU_INPUT_RING_CAPACITY], sizeof(record));
        if (record.kind || record.bytes > sizeof(record.data)) return false;
        for (unsigned i = 0; i < record.bytes; ++i) if (!input_byte(record.data[i])) return false;
        ++head;
        progress = true;
    }
    __atomic_store_n(&consumer->head, head, __ATOMIC_RELEASE);
    if (!progress) return true;
    if (!drain()) return false;
    tunix_terminal_message state{};
    state.readable = terminal.readable();
    state.settings = exported();
    return tunix_terminal_service(TU_TERMINAL_REPLY, &state) == 0;
}

bool configure(const tunix_termios& t, bool flush) {
    constexpr unsigned local =
        TU_ICANON | TU_ECHO | TU_ECHOE | TU_ECHOK | TU_ECHONL | TU_ISIG | TU_NOFLSH | TU_TOSTOP |
        TU_IEXTEN | TU_ECHOCTL;
    constexpr unsigned control = TU_CSIZE | TU_CREAD | TU_CLOCAL | TU_HUPCL;
    const auto framing = t.c_cflag & TU_CSIZE;
    if ((t.c_iflag & ~unsigned(TU_ICRNL | TU_IGNCR | TU_INLCR | TU_ISTRIP)) ||
        (t.c_oflag & ~unsigned(TU_OPOST | TU_ONLCR)) || (t.c_lflag & ~local) ||
        (t.c_cflag & ~control) || (framing && framing != TU_CS8) ||
        !tunix::terminal::valid_speed(t.c_ispeed) || !tunix::terminal::valid_speed(t.c_ospeed) ||
        t.c_cc[TU_VMIN] > 1 || t.c_cc[TU_VTIME] || t.c_cc[TU_VSTART] || t.c_cc[TU_VSTOP])
        return false;
    auto s = terminal.settings();
    s.signals = t.c_lflag & TU_ISIG;
    s.no_flush = t.c_lflag & TU_NOFLSH;
    s.interrupt = t.c_cc[TU_VINTR];
    s.quit = t.c_cc[TU_VQUIT];
    s.suspend = t.c_cc[TU_VSUSP];
    s.cr_to_nl = t.c_iflag & TU_ICRNL;
    s.ignore_cr = t.c_iflag & TU_IGNCR;
    s.nl_to_cr = t.c_iflag & TU_INLCR;
    s.strip = t.c_iflag & TU_ISTRIP;
    s.extensions = t.c_lflag & TU_IEXTEN;
    s.echo_control = t.c_lflag & TU_ECHOCTL;
    s.literal_next = t.c_cc[TU_VLNEXT];
    s.output_post = t.c_oflag & TU_OPOST;
    s.nl_to_crnl = t.c_oflag & TU_ONLCR;
    s.canonical = t.c_lflag & TU_ICANON;
    s.echo = t.c_lflag & TU_ECHO;
    s.erase_echo = t.c_lflag & TU_ECHOE;
    s.kill_echo = t.c_lflag & TU_ECHOK;
    s.echo_newline = t.c_lflag & TU_ECHONL;
    s.eof = t.c_cc[TU_VEOF];
    s.erase = t.c_cc[TU_VERASE];
    s.kill = t.c_cc[TU_VKILL];
    s.eol = t.c_cc[TU_VEOL];
    s.minimum = t.c_cc[TU_VMIN];
    if (terminal.configure(s, flush) != terminal_service::Result::accepted)
        return false;
    tostop = t.c_lflag & TU_TOSTOP;
    control_flags = t.c_cflag;
    input_speed = t.c_ispeed;
    output_speed = t.c_ospeed;
    return true;
}
}

extern "C" int main(int argc, char** argv) {
    if (argc != 2 || strcmp(argv[1], "--service-bootstrap") ||
        tunix_service_role() != TU_ROLE_TERMINAL)
        return 77;
    if (setsid() < 0)
        return 1;
    if (tunix_terminal_service(TU_TERMINAL_BIND, nullptr) < 0)
        return 1;
#if TUNIX_SELF_TESTS
    tunix_terminal_message invalid{};
    invalid.argument = 2000;
    invalid.size = 2;
    if (tunix_terminal_service(TU_TERMINAL_CELLS, &invalid) != -1 || errno != EINVAL)
        return 9;
    invalid = {};
    invalid.token = 2001;
    if (tunix_terminal_service(TU_TERMINAL_CELLS, &invalid) != -1 || errno != EINVAL)
        return 9;
    invalid = {};
    invalid.size = 1;
    if (tunix_terminal_service(TU_TERMINAL_CELLS, &invalid) != -1 || errno != EINVAL)
        return 9;
#endif
    unsigned idle = 0;
    for (;;) {
        bool progress;
        if (!direct_work(progress))
            return 6;
        if (!input_work(progress)) return 8;
        if (progress)
            idle = 0;
        tunix_terminal_message m{};
        const auto next = idle < 64 ? TU_TERMINAL_NEXT_NOWAIT : TU_TERMINAL_NEXT_TIMED;
        if (tunix_terminal_service(next, &m) < 0) {
            if (errno == EAGAIN || errno == EINTR) {
                if (idle < 64)
                    ++idle;
                brief_idle();
                continue;
            }
            return 2;
        }
        idle = 0;
        m.result = 0;
        switch (m.operation) {
        case TU_TERMINAL_ATTACH:
            m.result = attach(m);
            break;
        case TU_TERMINAL_DETACH:
            for (auto& client : clients)
                if (client.identity == m.token) {
                    terminal.detach(client.identity);
                    client = {};
                    break;
                }
            break;
        case TU_TERMINAL_DIRECT_POLL:
            break;
        case TU_TERMINAL_INPUT:
            for (unsigned i = 0; i < m.size; ++i) if (!input_byte(m.data[i])) return 5;
            break;
        case TU_TERMINAL_RESET:
            terminal.configure(terminal_service::Settings{}, true);
            terminal.flush_output();
            tostop = false;
            control_flags = TU_CS8 | TU_CREAD | TU_CLOCAL;
            input_speed = output_speed = 38400;
            break;
        case TU_TERMINAL_LOST:
            terminal.lost_input();
            break;
        case TU_TERMINAL_READ: {
            const auto read = terminal.begin_read(1, m.size);
            if (read.status != terminal_service::Transactions::Status::ready) {
                m.result = -TU_EAGAIN;
            } else {
                m.size = read.bytes;
                m.token = read.id;
                m.argument = read.idle;
                memcpy(m.data, read.data, read.bytes);
                m.result = read.bytes;
            }
            break;
        }
        case TU_TERMINAL_ACK:
            if (!terminal.finish_read(1, m.token, m.argument != 0))
                m.result = -TU_EINVAL;
            break;
        case TU_TERMINAL_WRITE:
            m.result = terminal.write(m.data, m.size);
            break;
        case TU_TERMINAL_SIZE: {
            // Report the service's logical viewport, not GOP pixel dimensions.
            const tunix_winsize size{terminal_service::Screen::height,
                                     terminal_service::Screen::width, 0, 0};
            memcpy(m.data, &size, sizeof(size));
            m.size = sizeof(size);
            break;
        }
        case TU_TERMINAL_GET:
            m.settings = exported();
            break;
        case TU_TERMINAL_SET:
            if (!configure(m.settings, m.argument == TU_TCSETSF))
                m.result = -TU_EINVAL;
            break;
        case TU_TERMINAL_FLUSH:
            if (m.argument > TU_TCIOFLUSH)
                m.result = -TU_EINVAL;
            else {
                if (m.argument != TU_TCOFLUSH)
                    terminal.flush_input();
                if (m.argument != TU_TCIFLUSH)
                    terminal.flush_output();
            }
            break;
        case TU_TERMINAL_DRAIN:
            // All accepted output is drained below before the ordered reply.
            break;
        default:
            m.result = -TU_EINVAL;
            break;
        }
        if (!drain())
            return 3;
        m.readable = terminal.readable();
        m.settings = exported();
        if (tunix_terminal_service(TU_TERMINAL_REPLY, &m) < 0)
            return 4;
    }
}
