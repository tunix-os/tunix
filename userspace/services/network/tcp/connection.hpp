/*-
 * SPDX-License-Identifier: BSD-3-Clause
 *
 * Copyright (c) 1982, 1986, 1988, 1990, 1993, 1994, 1995
 *	The Regents of the University of California.  All rights reserved.
 * Copyright (c) 2007-2008,2010
 *	Swinburne University of Technology, Melbourne, Australia.
 * Copyright (c) 2006-2007 Robert N. M. Watson
 * Copyright (c) 2009-2010 Lawrence Stewart <lstewart@freebsd.org>
 * Copyright (c) 2010 The FreeBSD Foundation
 * Copyright (c) 2010-2011 Juniper Networks, Inc.
 * All rights reserved.
 *
 * Portions of this software were developed at the Centre for Advanced Internet
 * Architectures, Swinburne University of Technology, by Lawrence Stewart,
 * James Healy and David Hayes, made possible in part by a grant from the Cisco
 * University Research Program Fund at Community Foundation Silicon Valley.
 *
 * Portions of this software were developed at the Centre for Advanced
 * Internet Architectures, Swinburne University of Technology, Melbourne,
 * Australia by David Hayes under sponsorship from the FreeBSD Foundation.
 *
 * Portions of this software were developed by Robert N. M. Watson under
 * contract to Juniper Networks, Inc.
 *
 * Redistribution and use in source and binary forms, with or without
 * modification, are permitted provided that the following conditions
 * are met:
 * 1. Redistributions of source code must retain the above copyright
 *    notice, this list of conditions and the following disclaimer.
 * 2. Redistributions in binary form must reproduce the above copyright
 *    notice, this list of conditions and the following disclaimer in the
 *    documentation and/or other materials provided with the distribution.
 * 3. Neither the name of the University nor the names of its contributors
 *    may be used to endorse or promote products derived from this software
 *    without specific prior written permission.
 *
 * THIS SOFTWARE IS PROVIDED BY THE REGENTS AND CONTRIBUTORS ``AS IS'' AND
 * ANY EXPRESS OR IMPLIED WARRANTIES, INCLUDING, BUT NOT LIMITED TO, THE
 * IMPLIED WARRANTIES OF MERCHANTABILITY AND FITNESS FOR A PARTICULAR PURPOSE
 * ARE DISCLAIMED.  IN NO EVENT SHALL THE REGENTS OR CONTRIBUTORS BE LIABLE
 * FOR ANY DIRECT, INDIRECT, INCIDENTAL, SPECIAL, EXEMPLARY, OR CONSEQUENTIAL
 * DAMAGES (INCLUDING, BUT NOT LIMITED TO, PROCUREMENT OF SUBSTITUTE GOODS
 * OR SERVICES; LOSS OF USE, DATA, OR PROFITS; OR BUSINESS INTERRUPTION)
 * HOWEVER CAUSED AND ON ANY THEORY OF LIABILITY, WHETHER IN CONTRACT, STRICT
 * LIABILITY, OR TORT (INCLUDING NEGLIGENCE OR OTHERWISE) ARISING IN ANY WAY
 * OUT OF THE USE OF THIS SOFTWARE, EVEN IF ADVISED OF THE POSSIBILITY OF
 * SUCH DAMAGE.
 */

// Native owner adaptation of synchronized input/close and tcp_output window
// update/delayed-ACK policies; see TCP-PORT.md for the pinned FreeBSD sources.
#pragma once
#include "../profile.hpp"
#include "buffer.hpp"
#include "recovery.hpp"
#include "receive_policy.hpp"
#include "receive_autotune.hpp"
#include "wire.hpp"
#include <errno.h>

namespace network::tcp {
enum class State : uint8_t {
    closed,
    syn_sent,
    syn_received,
    established,
    close_wait,
    fin_wait_1,
    fin_wait_2,
    closing,
    last_ack,
    time_wait
};

/** One connection, one owner. Output::emit copies a complete segment before
 * returning true; false means no submitted effect. Nothing in this class waits,
 * allocates, takes a foreign lock or exposes receive/retransmit pointers.
 * A socket offer must pin this object until commit/cancel. Tuple and timers stay
 * charged after FD release through protocol retirement (including TIME_WAIT). */
template <class Output, class Receiver = ReceiveBuffer<65536>, class Address = uint32_t, unsigned NetworkHeader = 20> class Connection {
    Output& output_;
    Address source_, destination_;
    uint16_t source_port_, destination_port_;
    State state_ = State::closed;
    SendBuffer<> send_;
    Receiver receive_;
    unsigned receive_max_, receive_target_, unfunded_target_{};
    ReceivePool* receive_pool_{};
    ReceiveAutotune receive_auto_;
    bool receive_automatic_{}, zero_advertised_{};
    uint64_t received_consumed_{};
    NewReno congestion_;
    Rto rto_;
    uint32_t iss_, irs_{}, una_, next_, maximum_, window_sequence_{}, window_ack_{};
    uint32_t peer_window_ = 65535;
    uint16_t mss_ = NetworkHeader == 40 ? 1220 : 536;
    uint8_t peer_scale_{}, local_scale_{};
    bool timestamps_{}, scaling_{}, sack_permitted_{};
    uint32_t recent_timestamp_{}, last_ack_sent_{}; // Actual ACK history for timestamp updates.
    // Highest promised edge, distinct from the latest rounded wire window.
    uint32_t advertised_ack_{}, advertised_bytes_ = ReceiveBuffer<>::capacity;
    uint64_t ack_delay_ns_{}, delayed_ack_at_{};
    bool coalesce_windows_{};
    uint64_t timestamp_age_{};
    uint64_t now_{}, retransmit_at_{}, persist_at_{}, expire_at_{}, last_input_{}, keep_at_{};
    uint64_t sample_at_{}, challenge_epoch_{}, handshake_at_{};
    bool handshake_sent_{}, handshake_valid_{};
    uint32_t sample_end_{};
    unsigned error_{}, retransmits_{}, persist_shift_{}, probes_{}, challenges_{};
    bool sample_{}, need_ack_{}, need_syn_{}, retry_{}, write_closed_{}, read_closed_{};
    bool fin_sent_{}, fin_acked_{}, keepalive_{}, orphaned_{}, nodelay_{}, connected_once_{};
    uint32_t fin_sequence_{};

    void handshake_rtt() {
        if (handshake_valid_ && now_ >= handshake_at_)
            rto_.sample(now_ - handshake_at_);
        handshake_valid_ = false;
    }

    bool synchronized() const {
        return state_ >= State::established && state_ != State::closed;
    }

    unsigned flight() const {
        return maximum_ - una_;
    }

    void arm() {
        if (maximum_ != una_ && !retransmit_at_ && peer_window_)
            retransmit_at_ = deadline(now_, rto_.interval());
    }

    void time_wait() {
        state_ = State::time_wait;
        expire_at_ = deadline(now_, 60 * second);
        retransmit_at_ = persist_at_ = keep_at_ = 0;
    }

    unsigned advertised_remaining() const {
        const auto advanced = uint32_t(receive_.next() - advertised_ack_);
        return advanced < advertised_bytes_ ? advertised_bytes_ - advanced : 0;
    }

    // FreeBSD tcp_output: suppress tiny window openings and never move a live
    // advertised right edge backward. FIN permanently closes the receive side.
    uint32_t advertised_window(uint8_t flags) const {
        unsigned space = receive_.window();
        const unsigned target_space = receive_.size() < receive_target_
                                          ? receive_target_ - receive_.size() : 0;
        if (space > target_space) space = target_space;
        if ((flags & rst) || receive_.eof())
            return 0;
        if (coalesce_windows_ && space < receive_.window_limit() / 4 && space < mss_)
            space = 0;
        const auto remaining = advertised_remaining();
        return space < remaining ? remaining : space;
    }

    /// Quantize downward so encoding never publishes unfunded alignment bytes.
    /// RFC 7323 permits sub-quantum edge retraction; the anchor below retains the
    /// highest old promise until received bytes exhaust it (also across wrap).
    uint16_t wire_window(uint8_t flags) const {
        const unsigned shift = (flags & syn) || !scaling_ ? 0 : local_scale_;
        const auto encoded = advertised_window(flags) >> shift;
        return uint16_t(encoded > 65535 ? 65535 : encoded);
    }

    bool window_update_due() const {
        const auto available = uint32_t(wire_window(ack)) << (scaling_ ? local_scale_ : 0);
        const auto remaining = advertised_remaining();
        if (!available || available <= remaining)
            return false;
        if (!remaining)
            return true; // Promptly advertise a meaningful zero-window reopening.
        // A substantial reopening must override a pending delayed ACK: the
        // peer may have exhausted full-segment credit at the old right edge.
        const auto gain = available - remaining;
        const auto capacity = receive_.window_limit();
        // Independent updates need substantial room. Ordinary data ACKs carry
        // intermediate increases without another packet or copied NIC hint.
        return (gain >= unsigned(2 * mss_) &&
                (gain >= capacity / 4 || available <= capacity / 8 || capacity <= 8u * mss_)) ||
               2 * gain >= capacity;
    }

    bool emit(uint32_t sequence, uint8_t flags, Bytes bytes = {}, unsigned train_mss = 0) {
        Header header{source_port_,
                      destination_port_,
                      sequence,
                      flags & ack ? receive_.next() : 0,
                      wire_window(flags),
                      0,
                      flags};
        Options options;
        if (flags & syn) {
            options.has_mss = true;
            options.mss = 1500 - NetworkHeader - 20;
            options.has_scale = state_ == State::syn_sent || scaling_;
            options.sack_permitted = state_ == State::syn_sent || sack_permitted_;
            options.scale = local_scale_; // Frozen from the growth ceiling before SYN.
        }
        if (!(flags & rst) && (state_ == State::syn_sent || timestamps_)) {
            options.has_timestamp = true;
            options.timestamp = uint32_t(now_ / 1000000);
            options.echo = recent_timestamp_;
        }
        if (!(flags & (syn | rst)) && (flags & ack) && sack_permitted_) {
            const unsigned overhead = timestamps_ ? 12 : 0;
            const auto wire_bytes = train_mss ? train_mss : bytes.size;
            const unsigned room = mss_ > wire_bytes + overhead ? mss_ - wire_bytes - overhead : 0;
            const unsigned blocks = room >= 12 ? (room - 4) / 8 : 0;
            const unsigned maximum = timestamps_ ? 3 : 4;
            options.sacks = receive_.sacks(options.blocks, blocks < maximum ? blocks : maximum);
        }
        if (train_mss) {
            if constexpr (requires { output_.emit_train(source_, destination_, header, options, bytes, train_mss); }) {
                if (!output_.emit_train(source_, destination_, header, options, bytes, train_mss))
                    return false;
            } else return false;
        } else if (!output_.emit(source_, destination_, header, options, bytes))
            return false;
        if (flags & syn) {
            if (!handshake_sent_) {
                handshake_sent_ = handshake_valid_ = true;
                handshake_at_ = now_;
            } else handshake_valid_ = false; // Karn: a repeated SYN/SYNACK is ambiguous.
        }
        if (flags & ack) {
            if (!(flags & (syn | rst)) && !receive_.eof() && !header.window &&
                !zero_advertised_ && receive_pool_) receive_pool_->zero_window();
            zero_advertised_ = !header.window;
            const unsigned shift = (flags & syn) || !scaling_ ? 0 : local_scale_;
            const uint32_t credit = uint32_t(header.window) << shift;
            if (profile::active && !(flags & (syn | rst))) {
                ++profile::active->values[profile::tcp_acks];
                profile::active->values[profile::tcp_sack_acks] += options.sacks != 0;
                profile::active->values[profile::tcp_credit_bytes] += credit;
            }
            if (credit >= advertised_remaining()) {
                advertised_ack_ = header.acknowledgement;
                advertised_bytes_ = credit;
            }
            last_ack_sent_ = header.acknowledgement;
            if (receive_automatic_) receive_auto_.output(now_, received_consumed_);
            need_ack_ = false;
            delayed_ack_at_ = 0; // A successful data/FIN ACK also retires a delayed pure ACK.
        }
        return true;
    }

    void challenge() {
        if (now_ - challenge_epoch_ >= second) {
            challenges_ = 0;
            challenge_epoch_ = now_;
        }
        if (challenges_ < 20) {
            ++challenges_;
            need_ack_ = true;
        }
    }

    void negotiated(const Segment& s) {
        mss_ = s.options.has_mss && s.options.mss ? s.options.mss : (NetworkHeader == 40 ? 1220 : 536);
        if (mss_ < 64)
            mss_ = 64;
        if (mss_ > 1500 - NetworkHeader - 20)
            mss_ = 1500 - NetworkHeader - 20;
        congestion_.initialize(mss_);
        sack_permitted_ = s.options.sack_permitted;
        scaling_ = s.options.has_scale;
        peer_scale_ = scaling_ ? (s.options.scale < 14 ? s.options.scale : 14) : 0;
        timestamps_ = s.options.has_timestamp;
        recent_timestamp_ = timestamps_ ? s.options.timestamp : 0;
        timestamp_age_ = now_;
        // SYN windows are never scaled, even when both peers negotiate scaling.
        peer_window_ = s.header.window;
        window_sequence_ = s.header.sequence;
        window_ack_ = s.header.acknowledgement;
        last_ack_sent_ = advertised_ack_ = receive_.next();
        advertised_bytes_ = receive_.window_limit() > 65535 ? 65535 : receive_.window_limit();
    }

    void acknowledged(uint32_t value) {
        const auto count = value - una_;
        if (!count)
            return;
        const bool limited = flight() >= congestion_.window();
        const auto data = uint32_t(value - send_.base());
        if (data <= send_.size())
            send_.acknowledge(value);
        else
            send_.acknowledge(send_.end()); // The only extra sequence unit is our FIN.
        una_ = value;
        if (after(value, next_))
            next_ = value;
        if (sample_ && after_equal(value, sample_end_)) {
            rto_.sample(now_ - sample_at_);
            sample_ = false;
        }
        rto_.progress();
        retransmits_ = 0;
        retry_ |= congestion_.acknowledged(value, count, limited);
        retransmit_at_ = 0;
        arm();
        if (fin_sent_ && after(value, fin_sequence_)) {
            fin_acked_ = true;
            if (state_ == State::fin_wait_1) {
                state_ = State::fin_wait_2;
                if (orphaned_)
                    expire_at_ = deadline(now_, 60 * second);
            } else if (state_ == State::closing)
                time_wait();
            else if (state_ == State::last_ack)
                state_ = State::closed;
        }
    }

    unsigned segment_limit() const {
        const unsigned overhead = sack_permitted_ ? 40 : timestamps_ ? 12 : 0;
        return mss_ > overhead ? mss_ - overhead : mss_ > 12 && timestamps_ ? mss_ - 12 : mss_;
    }

    bool retransmit() {
        sample_ = false; // Karn: never take an ambiguous RTT sample.
        if (state_ == State::syn_sent || state_ == State::syn_received)
            return emit(iss_, uint8_t(syn | (state_ == State::syn_received ? ack : 0)));
        uint8_t data[1460];
        // Retransmission cannot include newly appended, never-transmitted bytes.
        uint32_t sequence = una_;
        while (sequence != maximum_ && send_.sacked(sequence))
            ++sequence;
        unsigned room = 0;
        while (sequence + room != maximum_ && room < segment_limit() &&
               !send_.sacked(sequence + room))
            ++room;
        const auto count = send_.copy(sequence, data, room);
        if (count) {
            if (!emit(sequence, uint8_t(ack | push), {data, count}))
                return false;
            if (after(sequence + count, next_))
                next_ = sequence + count;
            return true;
        }
        if (!fin_sent_ || fin_acked_ || !emit(fin_sequence_, uint8_t(fin | ack)))
            return false;
        if (after(fin_sequence_ + 1, next_))
            next_ = fin_sequence_ + 1;
        return true;
    }

    void receive_data(const Segment& segment, uint32_t sequence) {
        // After final close there is no reader. Reset on previously unseen
        // payload (half-duplex close), but still process an overlapping FIN
        // whose payload is entirely a retransmission of consumed bytes.
        if (orphaned_ && !receive_.eof() && segment.payload.size &&
            after(sequence + uint32_t(segment.payload.size), receive_.next())) {
            abort(ECONNRESET, true);
            return;
        }
        const bool eof = receive_.eof();
        const auto previous = receive_.next();
        const bool reassembling = receive_.reassembling();
        if (profile::active && segment.payload.size) {
            ++profile::active->values[profile::tcp_data];
            profile::active->values[profile::tcp_gaps] += after(sequence, previous);
        }
        const bool changed = receive_.insert(sequence, segment.payload, segment.header.flags & fin);
        if (receive_automatic_ && segment.payload.size && !read_closed_) {
            // Count each delivered sequence byte once, including contiguous data
            // released when a hole closes. Reordering must not continually erase
            // evidence of a fast reader on a high bandwidth-delay path.
            const auto delivered = receive_.next() - previous - unsigned(!eof && receive_.eof());
            if (delivered) {
                const auto maximum = scaling_ ? receive_max_ : 65535;
                const auto target = receive_auto_.input(now_, rto_.smoothed(), delivered,
                    receive_.window_limit(), maximum, received_consumed_);
                if (target > receive_target_) receive_target_ = target;
            }
        }
        if (read_closed_)
            receive_.consume(receive_.size());
        if (segment.payload.size || (segment.header.flags & fin)) {
            // MSS is a maximum, not the peer's actual packet size (Slirp,
            // for example, sends 1440 after advertising 1460). Ordered bulk
            // data may coalesce; short PSH-marked tails remain prompt.
            const bool regular =
                changed && !reassembling && !receive_.reassembling() && sequence == previous &&
                receive_.next() == previous + uint32_t(segment.payload.size) &&
                (segment.payload.size >= segment_limit() || !(segment.header.flags & push)) &&
                !(segment.header.flags & fin) &&
                !receive_.eof() && receive_.window();
            if (need_ack_ || !ack_delay_ns_ || !regular || zero_advertised_ || delayed_ack_at_) {
                need_ack_ = true;
                delayed_ack_at_ = 0; // ACK at least every second ordinary segment.
            } else {
                delayed_ack_at_ = deadline(now_, ack_delay_ns_);
            }
        }
        if (!eof && receive_.eof()) {
            if (state_ == State::established)
                state_ = State::close_wait;
            else if (state_ == State::fin_wait_1) {
                if (fin_acked_)
                    time_wait();
                else
                    state_ = State::closing;
            } else if (state_ == State::fin_wait_2)
                time_wait();
        }
    }

public:
    Connection(Output& output, Address source, Address destination, uint16_t source_port,
               uint16_t destination_port, uint32_t iss, uint64_t now, unsigned receive_window = 32768,
               ReceivePool* pool = nullptr, unsigned receive_max = 65535)
        : output_(output), source_(source), destination_(destination), source_port_(source_port),
          destination_port_(destination_port), receive_(pool), receive_max_(receive_max),
          receive_target_(receive_window), receive_pool_(pool), iss_(iss), una_(iss), next_(iss), maximum_(iss),
          now_(now), last_input_(now) {
        send_.reset(iss + 1);
        receive_.reset(0);
        // FreeBSD tcp_usrreq: select the smallest scale covering the configured
        // ceiling, independently of initial funding. SYN credit stays unscaled.
        const ReceivePolicy policy{receive_window, receive_max_};
        if (!policy.valid() || receive_max_ > Receiver::capacity)
            __builtin_trap();
        local_scale_ = policy.scale();
        if (!receive_.window_limit(receive_window))
            __builtin_trap();
        advertised_bytes_ = receive_.window_limit();
        congestion_.initialize(mss_);
    }

    State state() const {
        return state_;
    }

    unsigned error() const {
        return error_;
    }

    uint32_t unacknowledged() const {
        return una_;
    }

    uint32_t maximum() const {
        return maximum_;
    }

    uint32_t receive_next() const {
        return receive_.next();
    }

    unsigned retained() const {
        return send_.size();
    }

    unsigned receive_occupied() const { return receive_.occupied(); }

    unsigned receive_limit() const { return receive_.window_limit(); }

    /// Owner checkpoint only. Reserve all backing before sending new credit.
    /// Failure does not affect queued bytes, read offers or the advertised edge.
    bool grow_receive(unsigned bytes) {
        if (!synchronized() || receive_.eof() || bytes > receive_max_ ||
            (!scaling_ && bytes > 65535)) return false;
        const auto old = receive_.window_limit();
        if (!receive_.grow(bytes)) {
            if (receive_pool_ && unfunded_target_ != bytes) receive_pool_->growth(false);
            unfunded_target_ = bytes;
            return false;
        }
        unfunded_target_ = 0;
        if (receive_pool_ && bytes > old) receive_pool_->growth(true);
        receive_target_ = bytes;
        need_ack_ = true;
        flush();
        return true;
    }

    unsigned receive_target() const { return receive_target_; }

    /// Configuration changes never revoke old credit. Allocation may complete
    /// later through the pool cache; the advertised extent remains fully backed.
    bool configure_receive(unsigned target, bool automatic) {
        if (target < (1u << local_scale_) || target > receive_max_ ||
            (synchronized() && !scaling_ && target > 65535)) return false;
        receive_target_ = target;
        receive_automatic_ = automatic;
        receive_auto_.reset();
        maintain_receive();
        return true;
    }

    void maintain_receive() {
        if (!synchronized() || orphaned_) return;
        if (receive_.eof()) {
            receive_.retire_empty_storage();
            return;
        }
        const unsigned target = !scaling_ && receive_target_ > 65535 ? 65535 : receive_target_;
        if (target > receive_.window_limit()) {
            if (receive_pool_ && unfunded_target_ == target) {
                const unsigned needed = Receiver::funding_chunks(target) -
                                        Receiver::funding_chunks(receive_.window_limit());
                const unsigned cached = receive_pool_->cached();
                if (cached < needed) {
                    receive_pool_->request(needed - cached);
                    // A competing flow or a budget reduction can leave just
                    // part of a refill available. Adopt its useful prefix
                    // before the owner trims surplus; retain the desired target
                    // for the next refill. Keep raw SYN credit available.
                    const unsigned reserve = Receiver::funding_chunks(65535);
                    if (cached <= reserve) return;
                    const unsigned funded = Receiver::funding_chunks(receive_.window_limit())
                                            + cached - reserve;
                    unsigned lo = receive_.window_limit(), hi = target;
                    while (hi - lo > 1) {
                        const unsigned mid = lo + (hi - lo) / 2;
                        if (Receiver::funding_chunks(mid) <= funded) lo = mid;
                        else hi = mid;
                    }
                    if (lo > receive_.window_limit()) {
                        (void)grow_receive(lo);
                        receive_target_ = unfunded_target_ = target;
                    }
                    return;
                }
            }
            (void)grow_receive(target);
        } else if (target < receive_.window_limit() &&
                   (receive_.eof() || receive_.size() + advertised_remaining() <= target) &&
                   receive_.shrink(target)) {
            need_ack_ = true;
            flush();
        }
    }

    unsigned readable() const {
        return receive_.size();
    }

    bool eof() const {
        return read_closed_ || receive_.eof() || (state_ == State::closed && !error_);
    }

    bool writable() const {
        // Advertise useful space after backpressure. A single ACK of a bulk
        // flight should not alternate poll and park for every MSS. As in the
        // Linux stream write-space test, the threshold scales with queued
        // bytes. An explicit nonblocking send can still use any free prefix.
        const unsigned space = send_.available();
        return (state_ == State::established || state_ == State::close_wait) && !write_closed_ &&
               space && space >= send_.size() / 2;
    }

    bool connected() const {
        return synchronized();
    }

    /** ICMP quotes have already matched the Internet owner's TX ledger. Check
     * this connection's live sequence range again before reducing its path MSS. */
    void path_error(uint32_t sequence, unsigned error, uint16_t mtu) {
        if (!in_window(sequence, una_, maximum_ - una_))
            return;
        if (error == EMSGSIZE && mtu >= (NetworkHeader == 40 ? 1280 : 68) && unsigned(mtu - NetworkHeader - 20) < mss_) {
            mss_ = mtu - NetworkHeader - 20;
            send_.clear_sacks();
            if (synchronized())
                next_ = una_;
            retry_ = true;
            flush();
        } else if (error == ECONNREFUSED && state_ == State::syn_sent)
            abort(error);
        // Established soft ICMP errors do not tear down a synchronized stream.
    }

    void clear_error() {
        error_ = 0;
    }

    void active_open() {
        state_ = State::syn_sent;
        need_syn_ = true;
        expire_at_ = deadline(now_, 75 * second);
        flush();
    }

    void passive_open(const Segment& s) {
        irs_ = s.header.sequence;
        receive_.reset(irs_ + 1);
        negotiated(s);
        state_ = State::syn_received;
        need_syn_ = true;
        expire_at_ = deadline(now_, 75 * second);
        flush();
    }

    /** SYN-cache expansion after its exact final ACK. No second SYN is sent. */
    void established(uint32_t peer_sequence, uint16_t peer_window, uint16_t mss) {
        Segment s;
        s.header.sequence = peer_sequence;
        s.header.window = peer_window;
        s.options.has_mss = true;
        s.options.mss = mss;
        irs_ = peer_sequence;
        receive_.reset(irs_ + 1);
        negotiated(s);
        una_ = next_ = maximum_ = iss_ + 1;
        state_ = State::established;
        connected_once_ = true;
        last_ack_sent_ = receive_.next();
    }

    /** Expand validated SYN-cache state. Final ACK payload/FIN is still handled
     * by input(), after the caller has published the connection's full tuple. */
    void established(const Segment& original_syn, const Segment& final_ack, uint64_t handshake_rtt = 0) {
        irs_ = original_syn.header.sequence;
        receive_.reset(irs_ + 1);
        negotiated(original_syn);
        if (handshake_rtt) rto_.sample(handshake_rtt);
        una_ = next_ = maximum_ = iss_ + 1;
        last_ack_sent_ = receive_.next();
        peer_window_ = uint32_t(final_ack.header.window) << peer_scale_;
        state_ = State::established;
        connected_once_ = true;
    }

    long append(Bytes bytes) {
        if (write_closed_ || (connected_once_ && state_ == State::closed))
            return -EPIPE;
        if (state_ != State::established && state_ != State::close_wait)
            return -ENOTCONN;
        const auto count = send_.append(bytes);
        if (!count && bytes.size)
            return -EAGAIN;
        flush();
        return count;
    }

    unsigned copy(uint8_t* bytes, unsigned capacity, unsigned offset = 0) const {
        return receive_.copy(bytes, capacity, offset);
    }

    bool consume(unsigned count) {
        if (!receive_.consume(count))
            return false;
        received_consumed_ += count;
        maintain_receive();
        if (count && !receive_.eof()) {
            // After FIN the receive window is permanently closed. Redundant
            // window-update ACKs can reach a peer that has already retired its
            // LAST_ACK state and provoke an unnecessary reset.
            if (!coalesce_windows_ || window_update_due()) {
                need_ack_ = true;
                delayed_ack_at_ = 0;
                flush();
            }
        }
        return true;
    }

    void shutdown(unsigned how) {
        if (how != 1) {
            read_closed_ = true;
            receive_.consume(receive_.size());
            need_ack_ = true;
        }
        if (how != 0) {
            write_closed_ = true;
            fin_sequence_ = send_.end();
        }
        flush();
    }

    /** Last socket reference disappeared. Retain protocol state through FIN/TIME_WAIT,
     * but bound FIN_WAIT_2 only for orphans; an application can still be reading. */
    void orphan() {
        orphaned_ = true;
        if (receive_.occupied()) {
            abort(ECONNRESET, true); // Closing with unread data is an abortive close.
            return;
        }
        // FIN retransmission, peer FIN and TIME_WAIT need sequence state only.
        // Return even large autotuned windows immediately to competing flows.
        receive_.retire_empty_storage();
        shutdown(1);
        if (state_ == State::fin_wait_2)
            expire_at_ = deadline(now_, 60 * second);
        else if (!expire_at_)
            expire_at_ = deadline(now_, 300 * second); // Bound orphan zero-window retention.
    }

    /// Refresh before application operations assign timestamps or new timers.
    void observe_time(uint64_t now) {
        if (now > now_)
            now_ = now;
    }

    /** Owner-only policy checkpoint. Shortening a delay never postpones an
     * existing ACK; disabling it flushes the pending acknowledgement promptly. */
    void ack_policy(uint64_t delay_ns, bool windows, uint64_t now) {
        observe_time(now);
        const bool changed = windows != coalesce_windows_;
        coalesce_windows_ = windows;
        ack_delay_ns_ = delay_ns;
        if (delayed_ack_at_) {
            if (!delay_ns) {
                delayed_ack_at_ = 0;
                need_ack_ = true;
            } else {
                const auto at = deadline(now_, delay_ns);
                if (at < delayed_ack_at_)
                    delayed_ack_at_ = at;
            }
        }
        if (changed && !receive_.eof() && advertised_window(ack) > advertised_remaining())
            need_ack_ = true;
        flush();
    }

    void nodelay(bool enabled) {
        nodelay_ = enabled;
        if (enabled)
            flush();
    }

    void keepalive(bool enabled) {
        keepalive_ = enabled;
        probes_ = 0;
        keep_at_ = enabled ? deadline(now_, 7200 * second) : 0;
    }

    void abort(unsigned error, bool send_reset = false) {
        if (send_reset && state_ != State::closed)
            (void)emit(next_, uint8_t(rst | ack));
        state_ = State::closed;
        error_ = error;
        retransmit_at_ = persist_at_ = expire_at_ = keep_at_ = 0;
        need_syn_ = need_ack_ = retry_ = false;
        delayed_ack_at_ = 0;
    }

    void input(const Segment& s, uint64_t now) {
        if (now < now_ || state_ == State::closed)
            return;
        now_ = now;
        const auto& h = s.header;
        if ((h.flags & (syn | fin)) == (syn | fin))
            return;
        if (state_ == State::syn_sent) {
            const bool valid_ack = (h.flags & ack) && after(h.acknowledgement, iss_) &&
                                   before_equal(h.acknowledgement, maximum_);
            if ((h.flags & ack) && !valid_ack) {
                if (!(h.flags & rst))
                    (void)emit(h.acknowledgement, rst);
                return;
            }
            if (h.flags & rst) {
                if (valid_ack)
                    abort(ECONNREFUSED);
                return;
            }
            if (!(h.flags & syn))
                return;
            irs_ = h.sequence;
            receive_.reset(irs_ + 1);
            negotiated(s);
            last_input_ = now_;
            probes_ = 0;
            if (valid_ack) {
                una_ = iss_ + 1;
                state_ = State::established;
                handshake_rtt();
                connected_once_ = true;
                retransmit_at_ = expire_at_ = 0;
                need_ack_ = true;
                need_syn_ = retry_ = false;
                receive_data(s, h.sequence + 1);
            } else {
                state_ = State::syn_received;
                need_syn_ = true;
            }
            flush();
            return;
        }
        if (state_ == State::time_wait) {
            if (!(h.flags & rst) && (h.flags & ack)) {
                // FreeBSD tcp_twcheck: do not answer an exact duplicate ACK.
                need_ack_ = (h.flags & (syn | fin)) || s.payload.size ||
                            h.sequence != receive_.next() || h.acknowledgement != next_;
                if ((h.flags & fin) && h.sequence + uint32_t(s.payload.size) + 1 == receive_.next())
                    expire_at_ = deadline(now_, 60 * second);
                flush();
            }
            return;
        }
        if (h.flags & rst) {
            if (h.sequence == receive_.next())
                abort(ECONNRESET);
            else if (in_window(h.sequence, receive_.next(), receive_.window()))
                challenge();
            flush();
            return;
        }
        if (state_ == State::syn_received && (h.flags & syn) && h.sequence == irs_) {
            if (!(h.flags & ack)) {
                need_syn_ = true;
                flush();
                return;
            }
            // Simultaneous open: the SYN is already consumed, the ACK is new.
            if (h.acknowledgement == iss_ + 1) {
                una_ = iss_ + 1;
                state_ = State::established;
                handshake_rtt();
                connected_once_ = true;
                retransmit_at_ = expire_at_ = 0;
                need_syn_ = retry_ = false;
                need_ack_ = true;
                receive_data(s, h.sequence + 1);
                flush();
            }
            return;
        }
        if (timestamps_ && s.options.has_timestamp &&
            before(s.options.timestamp, recent_timestamp_) &&
            now_ - timestamp_age_ <= 24ull * 24 * 60 * 60 * second) {
            // PAWS runs before ACK, window or payload state can change. RSTs
            // deliberately took the exact-sequence validation path above.
            need_ack_ = true;
            flush();
            return;
        }
        if (h.flags & syn) {
            challenge();
            flush();
            return;
        }
        const auto length = s.sequence_length();
        const auto left = receive_.next();
        const auto window = receive_.window();
        const bool acceptable =
            !length ? (!window ? h.sequence == left : in_window(h.sequence, left, window))
                    : window && (in_window(h.sequence, left, window) ||
                                 in_window(h.sequence + length - 1, left, window) ||
                                 in_window(left, h.sequence, length));
        if (!acceptable) {
            need_ack_ = true;
            flush();
            return;
        }
        if (!(h.flags & ack))
            return;
        if (after(h.acknowledgement, maximum_) ||
            uint32_t(h.acknowledgement - una_) == half_space) {
            challenge();
            flush();
            return;
        }
        if (state_ == State::syn_received) {
            if (h.acknowledgement != iss_ + 1) {
                (void)emit(h.acknowledgement, rst);
                return;
            }
            una_ = iss_ + 1;
            state_ = State::established;
            handshake_rtt();
            connected_once_ = true;
            retransmit_at_ = expire_at_ = 0;
            need_syn_ = retry_ = false;
        }
        if (timestamps_ && s.options.has_timestamp && before_equal(h.sequence, last_ack_sent_)) {
            recent_timestamp_ = s.options.timestamp;
            timestamp_age_ = now_;
        }
        last_input_ = now_;
        probes_ = 0;
        if (keepalive_)
            keep_at_ = deadline(now_, 7200 * second);
        const auto old_window = peer_window_;
        if (after(h.sequence, window_sequence_) ||
            (h.sequence == window_sequence_ && after_equal(h.acknowledgement, window_ack_))) {
            peer_window_ = uint32_t(h.window) << peer_scale_;
            window_sequence_ = h.sequence;
            window_ack_ = h.acknowledgement;
        }
        if (sack_permitted_ && after_equal(h.acknowledgement, una_))
            for (unsigned i = 0; i < s.options.sacks; ++i)
                send_.sack(s.options.blocks[i], h.acknowledgement, maximum_);
        if (after(h.acknowledgement, una_))
            acknowledged(h.acknowledgement);
        else if (h.acknowledgement == una_ && maximum_ != una_ && !s.payload.size &&
                 !(h.flags & fin) && peer_window_ == old_window && peer_window_)
            retry_ |= congestion_.duplicate(maximum_, flight());
        if (!old_window && peer_window_) {
            persist_at_ = 0;
            persist_shift_ = 0;
            retry_ |= flight() != 0;
            arm();
        }
        if (state_ != State::closed)
            receive_data(s, h.sequence);
        flush();
    }

    void flush() {
        if (state_ == State::closed)
            return;
        if (need_syn_) {
            if (!emit(iss_, uint8_t(syn | (state_ == State::syn_received ? ack : 0))))
                return;
            need_syn_ = false;
            maximum_ = next_ = iss_ + 1;
            arm();
            return;
        }
        if (state_ == State::syn_sent || state_ == State::syn_received) {
            if (retry_ && retransmit())
                retry_ = false;
            return;
        }
        if (!peer_window_ && (send_.size() || (write_closed_ && !fin_acked_))) {
            if (!persist_at_)
                persist_at_ = deadline(now_, second);
            retransmit_at_ = 0;
        }
        if (retry_ && maximum_ == una_)
            retry_ = false;
        if (retry_ && peer_window_ && maximum_ != una_) {
            if (!retransmit())
                return;
            retry_ = false;
            retransmit_at_ = deadline(now_, rto_.interval());
        }
        if (state_ == State::time_wait || !peer_window_) {
            if (need_ack_)
                (void)emit(next_, ack);
            return;
        }
        uint8_t data[1460];
        for (unsigned budget = 0; budget < 8; ++budget) {
            const auto limit =
                peer_window_ < congestion_.window() ? peer_window_ : congestion_.window();
            const auto outstanding = uint32_t(next_ - una_);
            if (outstanding >= limit)
                break;
            unsigned room = limit - outstanding;
            const unsigned mss = segment_limit();
            unsigned count = 0, capacity = 8 * 1460;
            if constexpr (NetworkHeader == 20 && requires { output_.train_buffer(source_, destination_, capacity); }) {
                // Charge the same fairness, flow-control and congestion budgets
                // as individual wire segments. Retransmits use software framing.
                if (next_ == maximum_ && room >= 2 * mss && send_.end() - next_ >= 2 * mss) {
                    const unsigned maximum = (8 - budget) * mss;
                    auto* scratch = output_.train_buffer(source_, destination_, capacity);
                    if (room > capacity) room = capacity;
                    unsigned n = scratch ? send_.copy(next_, scratch, room < maximum ? room : maximum) : 0;
                    n -= n % mss;
                    if (n >= 2 * mss && emit(next_, ack | push, {scratch, n}, mss)) {
                        count = n;
                        budget += n / mss - 1;
                    }
                }
            }
            const bool submitted = count != 0;
            if (!count) count = send_.copy(next_, data, room < mss ? room : mss);
            if (count) {
                // Nagle holds a short segment behind an outstanding flight.
                // Closing flushes the tail; retransmission never takes this path.
                if (!nodelay_ && !write_closed_ && flight() && count < segment_limit())
                    break;
                const auto end = next_ + count;
                if (!submitted && !emit(next_, uint8_t(ack | push), {data, count}))
                    break;
                if (!sample_ && !before(next_, maximum_)) {
                    sample_ = true;
                    sample_at_ = now_;
                    sample_end_ = end;
                }
                next_ = end;
                if (after(end, maximum_))
                    maximum_ = end;
                arm();
            } else if (write_closed_ && next_ == fin_sequence_) {
                if (!emit(next_, uint8_t(fin | ack)))
                    break;
                if (!fin_sent_) {
                    fin_sent_ = true;
                    state_ = state_ == State::close_wait ? State::last_ack : State::fin_wait_1;
                }
                ++next_;
                if (after(next_, maximum_))
                    maximum_ = next_;
                arm();
                break;
            } else
                break;
        }
        // A data/FIN segment above already carried the current ACK. Emit a
        // standalone one only when no outgoing segment retired the obligation.
        if (need_ack_)
            (void)emit(next_, ack);
    }

    /** Earliest protocol timer; UINT64_MAX means no timed work. Output credit
     * returns wake the owner separately, so an idle connection needs no polling. */
    uint64_t next_deadline() const {
        if (state_ == State::closed) return UINT64_MAX;
        uint64_t result = UINT64_MAX;
        const uint64_t timers[]{retransmit_at_, persist_at_, expire_at_, keep_at_, delayed_ack_at_};
        for (const auto at : timers)
            if (at && at < result) result = at;
        return result;
    }

    void tick(uint64_t now) {
        if (now < now_ || state_ == State::closed)
            return;
        now_ = now;
        maintain_receive();
        if (delayed_ack_at_ && now >= delayed_ack_at_) {
            delayed_ack_at_ = 0;
            need_ack_ = true; // Output pressure keeps this pending, without a timer busy loop.
        }
        if (expire_at_ && now >= expire_at_) {
            if (state_ == State::time_wait)
                state_ = State::closed;
            else
                abort(ETIMEDOUT);
            return;
        }
        if (persist_at_ && now >= persist_at_) {
            uint8_t data;
            const auto count = send_.copy(una_, &data, 1);
            if (emit(count ? una_ : una_ - 1, ack, count ? Bytes{&data, 1} : Bytes{})) {
                if (count && maximum_ == una_) {
                    maximum_ = next_ = una_ + 1;
                    sample_ = false;
                }
                if (persist_shift_ < 6)
                    ++persist_shift_;
                persist_at_ = deadline(now_, (uint64_t(1) << persist_shift_) * second);
            }
        }
        if (retransmit_at_ && now >= retransmit_at_ && !retry_) {
            if (++retransmits_ > 12) {
                abort(ETIMEDOUT);
                return;
            }
            send_.clear_sacks(); // Receiver may have reneged on selective ACKs.
            // Retransmit the old flight under the new congestion window. snd_max
            // remains the ACK validation bound; snd_nxt is the recovery cursor.
            if (synchronized())
                next_ = una_;
            congestion_.timeout(flight(), peer_window_, retransmits_ == 1);
            rto_.backoff();
            retry_ = true;
            sample_ = false;
            // Local output backpressure is not another network loss. Retry on the
            // next owner turn without repeatedly charging the same expiration.
            retransmit_at_ = deadline(now_, rto_.interval());
        }
        if (keep_at_ && now >= keep_at_ && synchronized() && state_ != State::time_wait) {
            if (probes_ == 9) {
                abort(ETIMEDOUT);
                return;
            }
            if (emit(una_ - 1, ack)) {
                ++probes_;
                keep_at_ = deadline(now_, 75 * second);
            }
        }
        flush();
    }
};
}
