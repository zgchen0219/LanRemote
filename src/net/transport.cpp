#include "net/transport.hpp"

#include "net/trust_store.hpp"

#include <asio/bind_executor.hpp>
#include <asio/connect.hpp>
#include <asio/executor_work_guard.hpp>
#include <asio/io_context.hpp>
#include <asio/ip/tcp.hpp>
#include <asio/post.hpp>
#include <asio/read.hpp>
#include <asio/ssl/stream.hpp>
#include <asio/steady_timer.hpp>
#include <asio/strand.hpp>
#include <asio/write.hpp>

#include <algorithm>
#include <condition_variable>
#include <deque>
#include <future>
#include <mutex>
#include <stdexcept>
#include <utility>

namespace lanremote {
namespace {

using namespace std::chrono_literals;
using asio::ip::tcp;

constexpr auto setupTimeout = 5s;
constexpr auto closingTimeout = 250ms;
constexpr std::size_t sendQueueSlots = 32;
constexpr std::size_t sendQueueBytes = 32 * 1024 * 1024;

template<class Start, class Cancel>
void runTimed(asio::io_context& io, std::stop_token stop, Start start, Cancel cancel, const char* description) {
    asio::steady_timer timer(io, setupTimeout);
    asio::error_code result;
    bool finished = false;
    bool timed_out = false;
    timer.async_wait([&](asio::error_code error) {
        if (!error && !finished) {
            timed_out = true;
            cancel();
        }
    });
    start([&](asio::error_code error) {
        result = error;
        finished = true;
        timer.cancel();
    });

    {
        const std::stop_callback interrupt(stop, [&] {
            asio::post(io, [&] {
                if (!finished) {
                    cancel();
                }
            });
        });
        io.run();
    }
    // Account for a stop request posted as run() was returning.
    io.restart();
    io.poll();
    io.restart();

    if (stop.stop_requested()) {
        throw asio::system_error(asio::error::operation_aborted, description);
    }
    if (timed_out) {
        throw asio::system_error(asio::error::timed_out, description);
    }
    if (result) {
        throw asio::system_error(result, description);
    }
}

} // namespace

struct TlsConnection::Impl : std::enable_shared_from_this<Impl> {
    using SendCompletion = std::function<void(asio::error_code)>;
    using ReadCompletion = std::function<void(std::exception_ptr, std::optional<Packet>)>;

    struct Outgoing {
        std::array<std::uint8_t, packetHeaderSize> header;
        std::vector<std::uint8_t> payload;
        SendCompletion completion;
        std::size_t size() const { return header.size() + payload.size(); }
    };

    Impl(std::shared_ptr<asio::io_context> io_context, tcp::socket socket, asio::ssl::context& context)
        : io(std::move(io_context)), strand(asio::make_strand(*io)), stream(std::move(socket), context),
          read_timer(strand), close_timer(strand) {}

    void handshake(bool server, std::string_view expected, std::stop_token stop) {
        asio::error_code endpoint_error;
        const auto endpoint = stream.lowest_layer().remote_endpoint(endpoint_error);
        if (!endpoint_error) {
            remote_ip = endpoint.address().to_string();
        }
        stream.lowest_layer().set_option(tcp::no_delay(true));
        runTimed(*io, stop, [&](auto complete) {
            stream.async_handshake(server ? asio::ssl::stream_base::server : asio::ssl::stream_base::client,
                                   asio::bind_executor(strand, std::move(complete)));
        }, [&] {
            asio::error_code ignored;
            stream.lowest_layer().cancel(ignored);
        }, "TLS handshake");
        peer = TlsContext::getPeerFingerprintSha256(stream.native_handle());
        version = SSL_get_version(stream.native_handle());
        if (!expected.empty() && !constantTimeEquals(peer, normalizeFingerprint(expected))) {
            throw std::runtime_error("TLS peer fingerprint mismatch");
        }
        work.emplace(asio::make_work_guard(*io));
    }

    template<class F>
    bool submit(F task) {
        std::lock_guard lock(mutex);
        if (!accepting) {
            return false;
        }
        asio::post(strand, std::move(task));
        return true;
    }

    bool queueWrite(Packet packet, std::size_t limit, SendCompletion complete = {}) {
        if (packet.header.payload_len != packet.payload.size()) {
            throw std::invalid_argument("Packet length mismatch");
        }
        Outgoing sending{encodeHeader(packet.header), std::move(packet.payload), std::move(complete)};
        const auto size = sending.size();
        std::lock_guard lock(mutex);
        if (!accepting || pending_count >= std::min(sendQueueSlots, limit) ||
            size > sendQueueBytes - pending_bytes) {
            return false;
        }
        asio::post(strand, [self = shared_from_this(), sending = std::move(sending)]() mutable {
            if (self->closing) {
                self->finishWrite(sending, asio::error::operation_aborted);
                return;
            }
            self->outgoing.push_back(std::move(sending));
            self->writeNext();
        });
        ++pending_count;
        pending_bytes += size;
        return true;
    }

    void finishWrite(Outgoing& item, asio::error_code error) {
        {
            std::lock_guard lock(mutex);
            --pending_count;
            pending_bytes -= item.size();
        }
        if (item.completion) {
            item.completion(error);
        }
    }

    void writeNext() {
        if (writing || closing || outgoing.empty()) {
            return;
        }
        writing = true;
        const auto& frame = outgoing.front();
        const std::array buffers{asio::buffer(frame.header), asio::buffer(frame.payload)};
        asio::async_write(stream, buffers, asio::bind_executor(strand,
            [self = shared_from_this()](asio::error_code error, std::size_t) {
                self->writing = false;
                self->finishWrite(self->outgoing.front(), error);
                self->outgoing.pop_front();
                if (error && !self->closing) {
                    self->beginClose(false, error.message());
                } else if (self->closing) {
                    self->finishPendingIO();
                } else {
                    self->writeNext();
                }
            }));
    }

    void readNext() {
        reading = true;
        asio::async_read(stream, asio::buffer(header_buffer), asio::bind_executor(strand,
            [self = shared_from_this()](asio::error_code error, std::size_t bytes) {
                if (error || self->closing) {
                    self->readFailure(error ? error : asio::error::operation_aborted,
                                      error == asio::error::eof && bytes == 0);
                    return;
                }
                try {
                    const auto header = decodeHeader(self->header_buffer);
                    self->incoming = {header, std::vector<std::uint8_t>(header.payload_len)};
                } catch (...) {
                    self->completeRead(std::current_exception(), std::nullopt);
                    self->beginClose(false, "Invalid TLS packet header");
                    return;
                }
                if (self->incoming.payload.empty()) {
                    self->readSuccess();
                } else {
                    self->readPayload();
                }
            }));
    }

    void readPayload() {
        asio::async_read(stream, asio::buffer(incoming.payload), asio::bind_executor(strand,
            [self = shared_from_this()](asio::error_code error, std::size_t) {
                if (error) {
                    self->readFailure(error, false);
                } else {
                    self->readSuccess();
                }
            }));
    }

    void readSuccess() {
        completeRead(nullptr, std::move(incoming));
        if (closing) {
            finishPendingIO();
        } else if (packet_handler) {
            readNext();
        }
    }

    void readFailure(asio::error_code error, bool eof) {
        const bool was_async = static_cast<bool>(packet_handler);
        const auto failure = eof ? std::exception_ptr{} : std::make_exception_ptr(
            asio::system_error(read_timed_out ? asio::error::timed_out : error, "Read TLS packet"));
        completeRead(failure, std::nullopt);
        if (closing) {
            finishPendingIO();
        } else if (was_async || !eof) {
            beginClose(eof, eof ? "Peer closed the connection" : error.message());
        }
    }

    void completeRead(std::exception_ptr error, std::optional<Packet> packet) {
        reading = false;
        read_timer.cancel();
        if (read_completion) {
            auto complete = std::exchange(read_completion, {});
            complete(error, std::move(packet));
        } else if (packet && !closing) {
            try {
                packet_handler(std::move(*packet));
            } catch (const std::exception& failure) {
                beginClose(false, failure.what());
            } catch (...) {
                beginClose(false, "Packet handler failed");
            }
        }
    }

    void readOnce(std::optional<std::chrono::milliseconds> timeout, ReadCompletion complete) {
        if (reading || packet_handler || closing) {
            complete(std::make_exception_ptr(std::logic_error("Connection cannot start a synchronous read")),
                     std::nullopt);
            return;
        }
        read_completion = std::move(complete);
        read_timed_out = false;
        const auto generation = ++read_generation;
        if (timeout) {
            read_timer.expires_after(*timeout);
            read_timer.async_wait([self = shared_from_this(), generation](asio::error_code error) {
                if (!error && self->reading && self->read_generation == generation) {
                    self->read_timed_out = true;
                    self->beginClose(false, "Read TLS packet timed out");
                }
            });
        }
        readNext();
    }

    void requestClose(bool graceful) {
        std::lock_guard lock(mutex);
        if (!accepting) {
            return;
        }
        asio::post(strand, [self = shared_from_this(), graceful] { self->beginClose(graceful, {}); });
        accepting = false;
    }

    void beginClose(bool graceful, std::string reason) {
        if (closing) {
            return;
        }
        {
            std::lock_guard lock(mutex);
            accepting = false;
        }
        closing = true;
        graceful_close = graceful;
        close_reason = std::move(reason);
        asio::error_code ignored;
        if (graceful) {
            stream.lowest_layer().cancel(ignored);
        } else {
            stopSocket();
        }
        finishPendingIO();
    }

    void finishPendingIO() {
        if (reading || writing || shutting_down || closed_on_strand) {
            return;
        }
        while (!outgoing.empty()) {
            finishWrite(outgoing.front(), asio::error::operation_aborted);
            outgoing.pop_front();
        }

        if (!graceful_close || !stream.lowest_layer().is_open()) {
            finishClose();
            return;
        }

        shutting_down = true;
        close_timer.expires_after(closingTimeout);
        close_timer.async_wait([self = shared_from_this()](asio::error_code error) {
            if (!error) {
                self->stopSocket();
            }
        });
        stream.async_shutdown(asio::bind_executor(strand, [self = shared_from_this()](asio::error_code) {
            self->close_timer.cancel();
            self->finishClose();
        }));
    }

    void stopSocket() {
        asio::error_code ignored;
        stream.lowest_layer().shutdown(tcp::socket::shutdown_both, ignored);
        stream.lowest_layer().close(ignored);
    }

    void finishClose() {
        stopSocket();
        closed_on_strand = true;
        packet_handler = {};
        if (close_handler) {
            auto handler = std::exchange(close_handler, {});
            try {
                handler(std::move(close_reason));
            } catch (...) {
                // A close notification must never interrupt cleanup.
            }
        }
        work.reset();
        {
            std::lock_guard lock(mutex);
            finished = true;
        }
        stopped.notify_all();
    }

    void waitClosed() {
        if (!strand.running_in_this_thread()) {
            std::unique_lock lock(mutex);
            stopped.wait(lock, [this] { return finished; });
        }
    }

    std::shared_ptr<asio::io_context> io;
    asio::strand<asio::io_context::executor_type> strand;
    asio::ssl::stream<tcp::socket> stream;
    std::optional<asio::executor_work_guard<asio::io_context::executor_type>> work;
    asio::steady_timer read_timer;
    asio::steady_timer close_timer;
    std::string peer;
    std::string version;
    std::string remote_ip;

    std::mutex mutex;
    std::condition_variable stopped;
    bool accepting{true};
    bool finished{};
    std::size_t pending_count{};
    std::size_t pending_bytes{};

    std::deque<Outgoing> outgoing;
    std::array<std::uint8_t, packetHeaderSize> header_buffer{};
    Packet incoming;
    PacketHandler packet_handler;
    CloseHandler close_handler;
    ReadCompletion read_completion;
    std::string close_reason;
    std::size_t read_generation{};
    bool reading{};
    bool read_timed_out{};
    bool writing{};
    bool closing{};
    bool graceful_close{};
    bool shutting_down{};
    bool closed_on_strand{};
};

TlsConnection::TlsConnection(std::shared_ptr<Impl> impl)
    : impl_(std::move(impl)), io_thread_([state = impl_] { state->io->run(); }) {}

TlsConnection::~TlsConnection() {
    cancel();
    if (io_thread_.get_id() == std::this_thread::get_id()) {
        // The thread itself retains Impl until all cancellation handlers have drained.
        io_thread_.detach();
    } else {
        io_thread_.join();
    }
}

void TlsConnection::sendPacket(const Packet& packet) {
    if (impl_->strand.running_in_this_thread()) {
        throw std::logic_error("Use trySendPacket from TLS callbacks");
    }
    auto complete = std::make_shared<std::promise<asio::error_code>>();
    auto result = complete->get_future();
    if (!impl_->queueWrite(packet, sendQueueSlots, [complete](asio::error_code error) { complete->set_value(error); })) {
        throw std::runtime_error("TLS send queue is full or closed");
    }
    if (const auto error = result.get()) {
        throw asio::system_error(error, "Write TLS packet");
    }
}

std::optional<Packet> TlsConnection::recvPacket() { return receive(std::nullopt); }

std::optional<Packet> TlsConnection::recvPacket(std::chrono::milliseconds timeout) { return receive(timeout); }

std::optional<Packet> TlsConnection::receive(std::optional<std::chrono::milliseconds> timeout) {
    auto state = impl_;
    if (state->strand.running_in_this_thread()) {
        throw std::logic_error("Cannot wait for a TLS packet from a TLS callback");
    }
    auto complete = std::make_shared<std::promise<std::optional<Packet>>>();
    auto result = complete->get_future();
    if (!state->submit([state, timeout, complete] {
        state->readOnce(timeout, [complete](std::exception_ptr error, std::optional<Packet> packet) {
            if (error) {
                complete->set_exception(error);
            } else {
                complete->set_value(std::move(packet));
            }
        });
    })) {
        return std::nullopt;
    }
    return result.get();
}

bool TlsConnection::trySendPacket(Packet packet, std::size_t max_pending) {
    return impl_->queueWrite(std::move(packet), max_pending);
}

void TlsConnection::startAsync(PacketHandler on_packet, CloseHandler on_closed) {
    if (!on_packet) {
        throw std::invalid_argument("Missing TLS packet handler");
    }
    auto state = impl_;
    auto start = [state, packet = std::move(on_packet), closed = std::move(on_closed)]() mutable {
        if (state->reading || state->packet_handler || state->closing) {
            throw std::logic_error("Connection cannot start an asynchronous reader");
        }
        state->packet_handler = std::move(packet);
        state->close_handler = std::move(closed);
        state->readNext();
    };
    if (state->strand.running_in_this_thread()) {
        start();
        return;
    }
    auto complete = std::make_shared<std::promise<void>>();
    auto result = complete->get_future();
    if (!state->submit([start = std::move(start), complete]() mutable {
        try {
            start();
            complete->set_value();
        } catch (...) {
            complete->set_exception(std::current_exception());
        }
    })) {
        throw std::runtime_error("TLS connection is closed");
    }
    result.get();
}

const std::string& TlsConnection::getPeerFingerprintSha256() const noexcept { return impl_->peer; }
std::string TlsConnection::protocolVersion() { return impl_->version; }

TransportKind TlsConnection::transportKind() const noexcept { return TransportKind::LanTls; }

TransportMetrics TlsConnection::metrics() const {
    std::lock_guard lock(impl_->mutex);
    return {.kind = transportKind(), .queued_bytes = impl_->pending_bytes, .max_queued_bytes = sendQueueBytes};
}

std::string TlsConnection::remoteEndpoint() const noexcept {
    try {
        return impl_->remote_ip;
    } catch (...) {
        return {};
    }
}

void TlsConnection::setNoDelay(bool enabled) {
    auto state = impl_;
    if (state->strand.running_in_this_thread()) {
        state->stream.lowest_layer().set_option(tcp::no_delay(enabled));
        return;
    }
    auto complete = std::make_shared<std::promise<asio::error_code>>();
    auto result = complete->get_future();
    if (!state->submit([state, complete, enabled] {
        asio::error_code error;
        state->stream.lowest_layer().set_option(tcp::no_delay(enabled), error);
        complete->set_value(error);
    })) {
        throw std::runtime_error("TLS connection is closed");
    }
    if (const auto error = result.get()) {
        throw asio::system_error(error, "Set TCP_NODELAY");
    }
}

void TlsConnection::close() {
    auto state = impl_;
    state->requestClose(true);
    state->waitClosed();
}

void TlsConnection::cancel() noexcept {
    try {
        impl_->requestClose(false);
    } catch (...) {
        // Cancellation is also called from the destructor.
    }
}

struct TlsServer::Impl {
    Impl(const TlsContext& identity, std::string_view address, std::uint16_t port)
        : context(identity.createServerContext()), acceptor(io, {asio::ip::make_address(address), port}),
          work(asio::make_work_guard(io)), local_port(acceptor.local_endpoint().port()),
          thread([this] { io.run(); }) {}

    ~Impl() {
        stop();
        work.reset();
        thread.join();
    }

    void stop() noexcept {
        if (stopped.request_stop()) {
            asio::post(io, [this] {
                asio::error_code ignored;
                acceptor.close(ignored);
            });
        }
    }

    asio::ssl::context context;
    asio::io_context io;
    tcp::acceptor acceptor;
    asio::executor_work_guard<asio::io_context::executor_type> work;
    const std::uint16_t local_port;
    std::stop_source stopped;
    std::thread thread;
};

TlsServer::TlsServer(const TlsContext& identity, std::string_view address, std::uint16_t port)
    : impl_(std::make_unique<Impl>(identity, address, port)) {}

TlsServer::~TlsServer() = default;
std::uint16_t TlsServer::port() const { return impl_->local_port; }
void TlsServer::stop() noexcept { impl_->stop(); }

std::unique_ptr<TlsConnection> TlsServer::accept(std::string_view expected_fingerprint) {
    auto handshake = acceptTcp();
    return handshake ? handshake(expected_fingerprint) : nullptr;
}

TlsServer::PendingHandshake TlsServer::acceptTcp() {
    const auto stop = impl_->stopped.get_token();
    if (stop.stop_requested()) {
        return nullptr;
    }

    struct AcceptedSocket {
        asio::io_context io;
        tcp::socket socket{io};
    };
    auto accepted = std::make_shared<AcceptedSocket>();
    auto complete = std::make_shared<std::promise<asio::error_code>>();
    auto result = complete->get_future();
    asio::post(impl_->io, [server = impl_.get(), accepted, complete] {
        if (server->stopped.stop_requested()) {
            complete->set_value(asio::error::operation_aborted);
            return;
        }
        server->acceptor.async_accept(accepted->socket, [complete](asio::error_code error) { complete->set_value(error); });
    });
    const auto error = result.get();

    if (stop.stop_requested()) {
        return nullptr;
    }
    if (error) {
        throw asio::system_error(error, "Accept TCP connection");
    }

    return [accepted, context = &impl_->context, stop](std::string_view expected) {
        if (!accepted->socket.is_open() || stop.stop_requested()) {
            return std::unique_ptr<TlsConnection>{};
        }
        auto io = std::shared_ptr<asio::io_context>(accepted, &accepted->io);
        auto state = std::make_shared<TlsConnection::Impl>(std::move(io), std::move(accepted->socket), *context);
        try {
            state->handshake(true, expected, stop);
        } catch (...) {
            if (stop.stop_requested()) {
                return std::unique_ptr<TlsConnection>{};
            }
            throw;
        }
        if (stop.stop_requested()) {
            return std::unique_ptr<TlsConnection>{};
        }
        return std::unique_ptr<TlsConnection>(new TlsConnection(std::move(state)));
    };
}

TlsClient::TlsClient(const TlsContext& identity) : context_(identity.createClientContext()) {}

std::unique_ptr<TlsConnection> TlsClient::connect(std::string_view host, std::uint16_t port,
                                                  std::string_view expected_fingerprint, std::stop_token stop) {
    if (stop.stop_requested()) {
        throw asio::system_error(asio::error::operation_aborted, "Connect TLS");
    }
    auto io = std::make_shared<asio::io_context>();
    tcp::resolver::results_type endpoints;
    asio::error_code address_error;
    const auto address = asio::ip::make_address(host, address_error);
    if (!address_error) {
        endpoints = tcp::resolver::results_type::create(tcp::endpoint(address, port), "", "");
    } else {
        tcp::resolver resolver(*io);
        runTimed(*io, stop, [&](auto complete) {
            resolver.async_resolve(host, std::to_string(port), [&, complete](asio::error_code error,
                                                                           tcp::resolver::results_type resolved) {
                endpoints = std::move(resolved);
                complete(error);
            });
        }, [&] { resolver.cancel(); }, "Resolve TLS peer");
    }

    tcp::socket socket(*io);
    runTimed(*io, stop, [&](auto complete) {
        asio::async_connect(socket, endpoints, [complete](asio::error_code error, const tcp::endpoint&) {
            complete(error);
        });
    }, [&] {
        asio::error_code ignored;
        socket.close(ignored);
    }, "Connect TCP");
    auto connection = std::make_shared<TlsConnection::Impl>(io, std::move(socket), context_);
    connection->handshake(false, expected_fingerprint, stop);
    return std::unique_ptr<TlsConnection>(new TlsConnection(std::move(connection)));
}

} // namespace lanremote
