// SPDX-License-Identifier: GPL-2.0-or-later
// Copyright (c) 2026 Tunix contributors

#include "../build_version.hpp"
#include "line.hpp"
#include "../owner_table.hpp"
#include "pty.hpp"
#include "screen.hpp"
#include "cursor.hpp"
#include "gpu_console.hpp"
#include "../input/link.hpp"
#include <tunix/terminal_service.h>
#include <tunix/terminal_direct.h>
#include <tunix/terminal_settings.hpp>
#include <tunix/service.h>
#include <tunix/display_console.h>
#include <errno.h>
#include <new>
#include <unistd.h>
#include <string.h>
#include <stdio.h>
#include <stdlib.h>

namespace {
terminal_service::GpuConsole graphics;
// Once a native scanout was committed, the firmware framebuffer may be stale.
bool native_console = false;

uint64_t now() {
    timespec time{};
    if (clock_gettime(CLOCK_MONOTONIC, &time))
        _exit(7);
    return uint64_t(time.tv_sec) * 1000000000 + time.tv_nsec;
}

/** One physical console; only the console-owner thread touches these fields.
 * Inactive VTs retain line discipline, clients and screen without painting. */
struct Console {
#if TUNIX_SCHED_WAKE_PROFILE
    uint64_t trace_id = 0;
#endif
    unsigned index = 0;
    Console* next = nullptr;
    bool active = false;
    terminal_service::Line line;
    terminal_service::Screen screen;
    unsigned last_cursor = UINT32_MAX, last_shape = TU_CURSOR_NONE;
    terminal_service::CursorBlink blink;
    uint64_t cursor_retry = UINT64_MAX;

    bool drain() {
        tunix_terminal_message message{};
        while ((message.size = line.terminal.output(message.data, sizeof(message.data)))) {
#if TUNIX_SCHED_WAKE_PROFILE
            message.id = trace_id;
#endif
            screen.feed(message.data, message.size);
            if (tunix_terminal_service(TU_TERMINAL_EMIT, &message) < 0 ||
                !line.terminal.consume_output(message.size))
                return false;
        }
        if (!active)
            return true;
        const auto cursor =
            blink.position(screen, screen.visible && screen.cursor_blink ? now() : 0);
        if (native_console) {
            if (graphics.active() && !graphics.draw(screen, cursor, screen.cursor_shape)) {
                // A lost display must not kill the PTY server or disconnect
                // applications. Keep the cells for a subsequent full repaint.
                graphics.close_session();
            }
            cursor_retry = UINT64_MAX;
            last_cursor = cursor;
            last_shape = screen.cursor_shape;
            return true;
        }
        bool painted = false;
        for (unsigned row = 0; row < screen.height; ++row) {
            if (!screen.dirty[row])
                continue;
            message = {};
            for (unsigned x = 0; x < screen.width;) {
                message.argument = row * screen.width + x;
                const unsigned remaining = screen.width - x;
                constexpr unsigned chunk = sizeof(message.data) / sizeof(tunix_terminal_cell);
                const unsigned count = remaining < chunk ? remaining : chunk;
                message.size = count * sizeof(tunix_terminal_cell);
                message.token = cursor;
                message.readable = screen.cursor_shape;
                memcpy(message.data, screen.cells + message.argument, message.size);
                long result;
                for (unsigned retry = 0; retry < 8; ++retry) {
                    result = tunix_terminal_service(TU_TERMINAL_CELLS, &message);
                    if (result != -1 || errno != EAGAIN)
                        break;
                }
                if (result < 0)
                    return false;
                x += count;
            }
            screen.dirty[row] = false;
            painted = true;
        }
        message = {};
        message.token = cursor;
        message.readable = screen.cursor_shape;
        if (!painted && (message.token != last_cursor || message.readable != last_shape) &&
            tunix_terminal_service(TU_TERMINAL_CELLS, &message) < 0) {
            // A missed animation frame can wait for the next owner turn. Keep the
            // last acknowledged cursor so transient logger contention is retried.
            cursor_retry = now() + 1000000;
            return errno == EAGAIN;
        }
        cursor_retry = UINT64_MAX;
        last_cursor = message.token;
        last_shape = message.readable;
        return true;
    }

    struct Direct {
        uint64_t identity = 0;
        const tunix_terminal_control_page* control = nullptr;
        const tunix_terminal_request_page* request = nullptr;
        tunix_terminal_response_page* response = nullptr;
        uint32_t seen = 0;
        uint64_t read_token = 0, read_deadline = 0;
        Direct *next{}, *previous{}, *hash_next{};
    };

    tunix::service::OwnerTable<Direct, tunix::service::MemberIdentity<Direct, &Direct::identity>>
        clients;

    long attach(const tunix_terminal_message& message) {
        if (!message.token || message.size != sizeof(tunix_terminal_attachment))
            return -TU_EINVAL;
        tunix_terminal_attachment addresses;
        memcpy(&addresses, message.data, sizeof(addresses));
        if (!addresses.control || !addresses.request || !addresses.response ||
            ((addresses.control | addresses.request | addresses.response) & 4095))
            return -TU_EINVAL;
        if (clients.find(message.token))
            return -TU_EINVAL;
        if (auto* available = clients.create(message.token)) {
            auto& client = *available;
            client.control =
                reinterpret_cast<const tunix_terminal_control_page*>(addresses.control);
            client.request =
                reinterpret_cast<const tunix_terminal_request_page*>(addresses.request);
            client.response = reinterpret_cast<tunix_terminal_response_page*>(addresses.response);
            return 0;
        }
        return -TU_EAGAIN;
    }

    bool direct_work(bool& progress) {
        progress = false;
        for (auto& client : clients) {
            if (client.read_token && now() >= client.read_deadline) {
                // An exposed delivery has an uncertain outcome. Releasing its
                // credit consumes the snapshot, never replaying it to another reader.
                line.terminal.detach(client.identity);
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
                result = long(line.terminal.write(data, size));
            } else if (operation == TU_TERMINAL_READ && size <= sizeof(data) &&
                       (client.control->rights & TU_RIGHT_READ)) {
                const auto delivery = line.terminal.begin_read(client.identity, size);
                if (delivery.status != terminal_service::Transactions::Status::ready)
                    result = -TU_EAGAIN;
                else if (!line.terminal.expose_read(client.identity, delivery.id))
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
                    line.terminal.finish_read(client.identity, token, delivered != 0)) {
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
            state.terminal = tunix_terminal_vt_wire(index);
            state.readable = line.terminal.readable();
            state.settings = exported();
            if (tunix_terminal_service(TU_TERMINAL_REPLY, &state))
                return false;
        }
        return true;
    }

    tunix_termios exported() {
        return line.exported();
    }

    bool input_byte(uint8_t byte) {
        const auto result = line.terminal.input(byte);
        if (result.signal != terminal_service::Signal::none) {
            tunix_terminal_message signal{};
            signal.terminal = tunix_terminal_vt_wire(index);
            signal.argument = result.signal == terminal_service::Signal::interrupt ? TU_SIGINT
                              : result.signal == terminal_service::Signal::quit    ? TU_SIGQUIT
                                                                                   : TU_SIGTSTP;
            if (tunix_terminal_service(TU_TERMINAL_SIGNAL, &signal) < 0)
                return false;
        }
        if (result.result == terminal_service::Result::backpressure) {
            if (!drain())
                return false;
            if (line.terminal.input(byte).result != terminal_service::Result::accepted)
                line.terminal.lost_input();
        }
        return true;
    }

    bool configure(const tunix_termios& t, bool flush) {
        return line.configure(t, flush);
    }
};

Console* consoles[TU_TERMINAL_VT_COUNT]{};
Console* allocated = nullptr;
Console* selected = nullptr;
unsigned columns, rows, active_vt;

Console* open_console(unsigned index) {
    if (consoles[index])
        return consoles[index];

    const auto cells = size_t(columns) * rows;
    auto* storage = malloc(sizeof(Console));
    auto* grid = static_cast<tunix_terminal_cell*>(calloc(cells, 2 * sizeof(tunix_terminal_cell)));
    auto* damage = static_cast<bool*>(calloc(rows, sizeof(bool)));
    if (!storage || !grid || !damage) {
        free(damage);
        free(grid);
        free(storage);
        return nullptr;
    }
    auto* console = new (storage) Console{};
    console->index = index;
    console->screen.initialize(columns, rows, grid, damage);
    console->next = allocated;
    allocated = consoles[index] = console;
    return console;
}

bool select_console(unsigned action) {
    unsigned index = action;
    if (action == TU_INPUT_VT_PREVIOUS)
        index = (active_vt + TU_TERMINAL_VT_COUNT - 1) % TU_TERMINAL_VT_COUNT;
    else if (action == TU_INPUT_VT_NEXT)
        index = (active_vt + 1) % TU_TERMINAL_VT_COUNT;
    if (index >= TU_TERMINAL_VT_COUNT)
        return false;
    if (index == active_vt)
        return true;
    auto* console = open_console(index);
    if (!console)
        return true; // Keep the current screen and keyboard focus under memory pressure.
    tunix_terminal_message message{};
    message.argument = index;
    if (tunix_terminal_service(TU_TERMINAL_VT_SELECT, &message))
        return false;
    // Each VT retains its own unfinished line and parser state. Switching
    // changes only keyboard focus and the viewport.
    selected->active = false;
    active_vt = index;
    selected = console;
    selected->active = true;
    for (unsigned y = 0; y < selected->screen.height; ++y)
        selected->screen.dirty[y] = true;
    selected->last_cursor = UINT32_MAX;
    return selected->drain();
}

input::Link input_link;
uint32_t input_lost = 0;
bool input_open = false;

bool input_work(bool& progress) {
    uint64_t changed = 0;
    if (!input_link.connect())
        return false;
    const bool open = input_link.open();
    if (open != input_open) {
        selected->line.terminal.lost_input();
        changed |= UINT64_C(1) << active_vt;
        input_open = open;
        input_lost = 0;
    }
    if (!open)
        return true;
    const auto* producer = input_link.producer;
    auto* consumer = input_link.consumer;
    const auto tail = __atomic_load_n(&producer->tail, __ATOMIC_ACQUIRE);
    auto head = __atomic_load_n(&consumer->head, __ATOMIC_RELAXED);
    const auto lost = __atomic_load_n(&producer->lost, __ATOMIC_ACQUIRE);
    if (tail - head > TU_INPUT_RING_CAPACITY)
        return false;
    if (lost != input_lost) {
        input_lost = lost;
        selected->line.terminal.lost_input();
        changed |= UINT64_C(1) << active_vt;
        head = tail;
        progress = true;
    }
    while (head != tail) {
        tunix_input_ring_record record{};
        memcpy(&record, &producer->records[head % TU_INPUT_RING_CAPACITY], sizeof(record));
        if (record.bytes > sizeof(record.data))
            return false;
        if (record.kind == TU_INPUT_VT_SELECT) {
            if (record.bytes != 1 || !select_console(record.data[0]))
                return false;
        } else if (record.kind == TU_INPUT_TEXT) {
#if TUNIX_SCHED_WAKE_PROFILE
            selected->trace_id = producer->trace_ids[head % TU_INPUT_RING_CAPACITY];
            tunix_input_service(TU_INPUT_TRACE_CONSUME,
                                reinterpret_cast<void*>(selected->trace_id));
#endif
            changed |= UINT64_C(1) << active_vt;
            for (unsigned i = 0; i < record.bytes; ++i)
                if (!selected->input_byte(record.data[i]))
                    return false;
        } else
            return false;
        ++head;
        progress = true;
    }
    __atomic_store_n(&consumer->head, head, __ATOMIC_RELEASE);
    // One ring batch may cross focus changes. Publish every touched endpoint,
    // including a now-inactive reader; otherwise its completed line could stay
    // asleep until another key arrives on that VT.
    for (; changed; changed &= changed - 1) {
        auto& console = *consoles[__builtin_ctzll(changed)];
        if (!console.drain())
            return false;
#if TUNIX_SCHED_WAKE_PROFILE
        console.trace_id = 0;
#endif
        tunix_terminal_message state{};
        state.terminal = tunix_terminal_vt_wire(console.index);
        state.readable = console.line.terminal.readable();
        state.settings = console.exported();
        if (tunix_terminal_service(TU_TERMINAL_REPLY, &state))
            return false;
    }
    return true;
}

// Stage every physical VT before presenting its first frame on a new geometry.
// Only a successful draw or modeset publishes grids and signals applications.
template <class Paint> int replace_grids(unsigned width, unsigned height, Paint paint) {
    struct Prepared {
        Prepared* next;
        Console* console;
        terminal_service::Screen screen;
        bool changed;
    };

    Prepared* prepared = nullptr;
    Prepared* visible = nullptr;
    int error = 0;
    // Allocate all VT grids before asking the driver to change the output.
    for (auto* console = allocated; console; console = console->next) {
        auto* entry = static_cast<Prepared*>(malloc(sizeof(Prepared)));
        auto* cells = static_cast<tunix_terminal_cell*>(
            malloc(size_t(width) * height * 2 * sizeof(tunix_terminal_cell)));
        auto* dirty = static_cast<bool*>(malloc(height * sizeof(bool)));
        if (!entry || !cells || !dirty) {
            free(entry);
            free(cells);
            free(dirty);
            error = ENOMEM;
            break;
        }
        const bool changed = width != console->screen.width || height != console->screen.height;
        *entry = {prepared, console, console->screen, changed};
        entry->screen.resize(width, height, cells, dirty);
        prepared = entry;
        if (console == selected)
            visible = entry;
    }

    if (!error) {
        auto& screen = visible->screen;
        const auto cursor = screen.visible ? screen.row * width + screen.column : width * height;
        error = paint(screen, cursor);
        if (!error) {
            columns = width;
            rows = height;
            for (auto* entry = prepared; entry; entry = entry->next) {
                const auto previous = entry->console->screen;
                entry->console->screen = entry->screen;
                entry->screen = previous;
                if (entry->changed) {
                    tunix_terminal_message signal{};
                    signal.terminal = tunix_terminal_vt_wire(entry->console->index);
                    signal.argument = TU_SIGWINCH;
                    tunix_terminal_service(TU_TERMINAL_SIGNAL, &signal);
                }
            }
        }
    }
    while (prepared) {
        auto* entry = prepared;
        prepared = entry->next;
        free(entry->screen.cells);
        free(entry->screen.dirty);
        free(entry);
    }
    return error;
}

int change_mode(const tunix_display_console& request,
                const tunix_display_metadata* timing = nullptr) {
    if (!timing && request.width == graphics.width() && request.height == graphics.height())
        return 0;
    unsigned width, height;
    if (!graphics.geometry(request.width, request.height, width, height))
        return EINVAL;

    return replace_grids(width, height, [&](auto& screen, unsigned cursor) {
        return graphics.modeset(request.width, request.height, screen, cursor, timing);
    });
}

long fetch_work(bool progress, tunix_terminal_message& m) {
    if (progress)
        return tunix_terminal_service(TU_TERMINAL_NEXT_NOWAIT, &m);
    bool pending = false, legacy = false;
    m.token = selected->blink.next_phase;
    if (selected->cursor_retry < m.token)
        m.token = selected->cursor_retry;
    for (auto* console = allocated; console; console = console->next) {
        for (auto& client : console->clients) {
            if (client.read_token && client.read_deadline < m.token)
                m.token = client.read_deadline;
            if (!__atomic_load_n(&client.control->open, __ATOMIC_ACQUIRE))
                continue;
            if (!__atomic_load_n(&client.request->wake_capable, __ATOMIC_ACQUIRE))
                legacy = true;
            __atomic_store_n(&client.response->owner_armed, 1u, __ATOMIC_SEQ_CST);
            pending |= __atomic_load_n(&client.request->sequence, __ATOMIC_ACQUIRE) > client.seen;
        }
    }
    // Ring close/replacement latches a kernel lane kick independently of this page.
    if (input_link.open()) {
        legacy |= !__atomic_load_n(&input_link.producer->wake_capable, __ATOMIC_ACQUIRE);
        __atomic_store_n(&input_link.consumer->owner_armed, 1u, __ATOMIC_SEQ_CST);
        pending |= __atomic_load_n(&input_link.producer->tail, __ATOMIC_ACQUIRE) !=
                   __atomic_load_n(&input_link.consumer->head, __ATOMIC_RELAXED);
        pending |= __atomic_load_n(&input_link.producer->lost, __ATOMIC_ACQUIRE) != input_lost;
    }
    const auto next = pending  ? TU_TERMINAL_NEXT_NOWAIT
                      : legacy ? TU_TERMINAL_NEXT_TIMED
                               : TU_TERMINAL_VT_BLOCK;
    const long fetched = tunix_terminal_service(next, &m);
    for (auto* console = allocated; console; console = console->next)
        for (auto& client : console->clients)
            __atomic_store_n(&client.response->owner_armed, 0u, __ATOMIC_RELEASE);
    if (input_link.open())
        __atomic_store_n(&input_link.consumer->owner_armed, 0u, __ATOMIC_RELEASE);
    return fetched;
}

}

int run(int argc, char** argv) {
    const bool use_gpu = argc == 2 && !strcmp(argv[1], "--service-display");
    if (argc != 2 || (!use_gpu && strcmp(argv[1], "--service-bootstrap")) ||
        tunix_service_role() != TU_ROLE_TERMINAL)
        return 77;
    if (setsid() < 0)
        return 1;
    if (tunix_terminal_service(TU_TERMINAL_BIND, nullptr) < 0)
        return 1;
    tunix_terminal_message geometry{};
    if (tunix_terminal_service(TU_TERMINAL_GEOMETRY, &geometry) < 0)
        return 1;
    columns = geometry.argument;
    rows = geometry.size;
    if (use_gpu) {
        if (graphics.enroll(0)) {
            native_console = true;
            columns = graphics.columns();
            rows = graphics.rows();
        } else {
            graphics.close_session();
            dprintf(2, "terminal-srv: GPU enrollment failed; using firmware console\n");
        }
        close(0);
    }
    if (!columns || !rows || size_t(columns) * rows > SIZE_MAX / (2 * sizeof(tunix_terminal_cell)))
        return 1;
    selected = open_console(0);
    if (!selected)
        return 1;
    tunix_terminal_message startup{};
    if (tunix_terminal_service(TU_TERMINAL_VT_SELECT, &startup))
        return 1;
    selected->active = true;
#if TUNIX_SELF_TESTS
    tunix_terminal_message invalid{};
    invalid.argument = geometry.argument * geometry.size;
    invalid.size = sizeof(tunix_terminal_cell);
    if (tunix_terminal_service(TU_TERMINAL_CELLS, &invalid) != -1 || errno != EINVAL)
        return 9;
    invalid = {};
    invalid.token = geometry.argument * geometry.size + 1;
    if (tunix_terminal_service(TU_TERMINAL_CELLS, &invalid) != -1 || errno != EINVAL)
        return 9;
    invalid = {};
    invalid.size = 1;
    if (tunix_terminal_service(TU_TERMINAL_CELLS, &invalid) != -1 || errno != EINVAL)
        return 9;
    invalid = {};
    invalid.readable = TU_CURSOR_NONE;
    if (tunix_terminal_service(TU_TERMINAL_CELLS, &invalid) != -1 || errno != EINVAL)
        return 9;
#endif
    if (!terminal_service::start_pty_workers())
        return 10;
    for (;;) {
        bool progress = false;
        for (auto* console = allocated; console; console = console->next) {
            bool changed = false;
            if (!console->drain() || !console->direct_work(changed))
                return 6;
            progress |= changed;
        }
        if (!input_work(progress))
            return 8;
        tunix_terminal_message m{};
        const long fetched = fetch_work(progress, m);
        if (fetched < 0) {
            if (errno == EAGAIN || errno == EINTR)
                continue;
            return 2;
        }
        if (m.operation == TU_TERMINAL_DIRECT_POLL)
            continue;
        if (!tunix_terminal_is_vt(m.terminal))
            return 11;
        auto* opened = open_console(tunix_terminal_vt_index(m.terminal));
        if (!opened) {
            m.result = -TU_ENOMEM;
            m.readable = 0;
            m.settings = {};
            if (tunix_terminal_service(TU_TERMINAL_REPLY, &m) < 0)
                return 4;
            continue;
        }
        auto& console = *opened;
        auto& terminal = console.line.terminal;
        const auto admission = m.result;
        m.result = 0;
        switch (m.operation) {
        case TU_TERMINAL_ATTACH:
            m.result = console.attach(m);
            break;
        case TU_TERMINAL_DETACH:
            if (auto* client = console.clients.find(m.token)) {
                terminal.detach(client->identity);
                console.clients.remove(*client);
            }
            break;
        case TU_TERMINAL_DIRECT_POLL:
            break;
        case TU_TERMINAL_RESET:
            terminal.configure(terminal_service::Settings{}, true);
            terminal.flush_output();
            console.line.tostop = false;
            console.line.control_flags = TU_CS8 | TU_CREAD | TU_CLOCAL;
            console.line.input_speed = console.line.output_speed = 38400;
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
        case TU_TERMINAL_NEW_DISPLAY: {
            if (m.argument == UINT32_MAX) {
                m.result = admission;
                break;
            }
            const int scope = int(m.argument);
            if (graphics.peer_connected()) {
                close(scope);
                m.result = -TU_EBUSY;
                break;
            }
            graphics.close_session();
            if (!graphics.enroll(scope)) {
                m.result = -TU_ENODEV;
            } else {
                native_console = true;
                if (graphics.columns() != columns || graphics.rows() != rows) {
                    m.result = -replace_grids(
                        graphics.columns(), graphics.rows(), [&](auto& screen, unsigned cursor) {
                            return graphics.draw(screen, cursor, screen.cursor_shape) ? 0 : EIO;
                        });
                } else if (!selected->drain() || !graphics.active()) {
                    m.result = -TU_EIO;
                }
            }
            if (m.result)
                graphics.close_session();
            close(scope);
            break;
        }
        case TU_TERMINAL_PARK_DISPLAY:
            m.result = graphics.park() ? 0 : -TU_EIO;
            break;
        case TU_TERMINAL_MODE: {
            if (!graphics.active()) {
                m.result = -TU_ENOTSUP;
                break;
            }
            if (m.size == sizeof(tunix_display_timing_control)) {
                tunix_display_timing_control control;
                memcpy(&control, m.data, sizeof(control));
                tunix_display_metadata record{};
                const auto& ref = control.record;
                int error = graphics.query_mode(control.mode, ref.provider, ref.revision, record);
                if (!error && control.operation == TU_DISPLAY_TIMING_SET) {
                    if (!ref.revision || ref.provider != record.provider ||
                        ref.output != record.output || ref.timing != record.timing)
                        error = ESTALE;
                    else if (!(record.flags & TU_DISPLAY_CURRENT_MODE)) {
                        tunix_display_console request{};
                        request.width = record.width;
                        request.height = record.height;
                        error = change_mode(request, &record);
                    }
                } else if (!error) {
                    control.record = record;
                    memcpy(m.data, &control, sizeof(control));
                }
                m.result = -error;
                break;
            }
            tunix_display_console request{};
            if (m.size != sizeof(request)) {
                m.result = -TU_EINVAL;
                break;
            }
            memcpy(&request, m.data, sizeof(request));
            if (request.operation == TU_DISPLAY_CONSOLE_SET) {
                m.result = -change_mode(request);
            } else {
                request.width = graphics.width();
                request.height = graphics.height();
                request.connector = graphics.connector();
                request.column = columns;
                request.row = rows;
                request.flexible = graphics.flexible();
                memcpy(m.data, &request, sizeof(request));
            }
            break;
        }
        case TU_TERMINAL_RESIZE: {
            m.argument = 0;
            if (!native_console) {
                m.result = -TU_ENOTSUP;
                break;
            }
            tunix_winsize requested{};
            memcpy(&requested, m.data, sizeof(requested));
            const unsigned w = requested.ws_col, h = requested.ws_row;
            if (m.size != sizeof(requested) || !w || !h || w > columns || h > rows) {
                m.result = -TU_EINVAL;
                break;
            }
            if (w == console.screen.width && h == console.screen.height)
                break;
            auto* grid = static_cast<tunix_terminal_cell*>(
                calloc(size_t(w) * h, 2 * sizeof(tunix_terminal_cell)));
            auto* damage = static_cast<bool*>(calloc(h, sizeof(bool)));
            if (!grid || !damage) {
                free(grid);
                free(damage);
                m.result = -TU_ENOMEM;
                break;
            }
            auto* previous = console.screen.cells;
            auto* previous_damage = console.screen.dirty;
            console.screen.resize(w, h, grid, damage);
            free(previous);
            free(previous_damage);
            m.argument = 1; // Kernel signals the foreground group after the committed reply.
            break;
        }
        case TU_TERMINAL_SIZE: {
#if TUNIX_GPU_CONSOLE_TEST
            if (console.index == 0) {
                tunix_terminal_message sample{};
                sample.size = snprintf(reinterpret_cast<char*>(sample.data), sizeof(sample.data),
                                       "console-metrics: batches=%llu damage-bytes=%llu\n",
                                       static_cast<unsigned long long>(graphics.presented_batches),
                                       static_cast<unsigned long long>(graphics.damaged_bytes));
                tunix_terminal_service(TU_TERMINAL_EMIT, &sample);
            }
#endif
            // Report the service's logical viewport, not GOP pixel dimensions.
            const tunix_winsize size{uint16_t(console.screen.height),
                                     uint16_t(console.screen.width), 0, 0};
            memcpy(m.data, &size, sizeof(size));
            m.size = sizeof(size);
            break;
        }
        case TU_TERMINAL_GET:
            m.settings = console.exported();
            break;
        case TU_TERMINAL_SET:
            if (!console.configure(m.settings, m.argument == TU_TCSETSF))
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
        if (!console.drain())
            return 3;
        m.readable = terminal.readable();
        m.settings = console.exported();
        if (tunix_terminal_service(TU_TERMINAL_REPLY, &m) < 0)
            return 4;
    }
}

extern "C" int main(int argc, char** argv) {
    if (tunix::service::report_version(argc, argv, "terminal-srv"))
        return 0;
    const int result = run(argc, argv);
    dprintf(2, "terminal-srv: stopped error=%d errno=%d\n", result, errno);
    return result;
}
