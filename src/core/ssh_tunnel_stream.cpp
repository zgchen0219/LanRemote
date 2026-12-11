#include "core/ssh_tunnel_stream.hpp"

#include "core/session_protocol.hpp"

#include <asio/posix/stream_descriptor.hpp>
#include <asio/post.hpp>
#include <asio/steady_timer.hpp>
#include <asio/write.hpp>

#include <array>
#include <cerrno>
#include <condition_variable>
#include <cstddef>
#include <cstdint>
#include <deque>
#include <exception>
#include <fcntl.h>
#include <memory>
#include <mutex>
#include <optional>
#include <string>
#include <sys/socket.h>
#include <sys/stat.h>
#include <system_error>
#include <thread>
#include <unistd.h>
#include <utility>
#include <vector>

namespace lanremote::ssh {
namespace {

constexpr std::size_t sendReadAhead = 4;
constexpr std::size_t maxQueuedControl = 32;
// A negotiated window bounds bytes already accepted by TLS/QUIC but not
// written to the peer's local socket or pipe (including short reads).
constexpr std::uint64_t deliveryWindow = 32;
constexpr std::size_t receiveBudget = 2U * 1024 * 1024;

void duplicate(asio::posix::stream_descriptor& stream, int fd) {
    int copy;
    do {
        copy = ::fcntl(fd, F_DUPFD_CLOEXEC, 0);
    } while (copy < 0 && errno == EINTR);
    if (copy < 0) throw std::system_error(errno, std::generic_category(), "Duplicate SSH stream descriptor");
    asio::error_code error;
    stream.assign(copy, error);
    if (error) {
        ::close(copy);
        throw asio::system_error(error, "Assign SSH stream descriptor");
    }
}

} // namespace

struct TunnelStream::Impl : std::enable_shared_from_this<Impl> {
    // The transport only holds this gate weakly. Closing it synchronizes with
    // callbacks that could otherwise post after the host event loop was destroyed.
    struct Ingress {
        std::mutex mutex;
        asio::io_context* io{};
        std::size_t reserved{};
    };

    Impl(asio::io_context& loop, std::shared_ptr<IChannel> transport, int input, int output,
         bool socketOutput, bool deliveryAcknowledgments, Finished closed)
        : io(loop), channel(std::move(transport)), reader(io), writer(io), timer(io),
          isSocket(socketOutput), acknowledgesDelivery(deliveryAcknowledgments), finished(std::move(closed)) {
        if (!isSocket) {
            struct stat st{};
            if (::fstat(output, &st) == 0 && S_ISSOCK(st.st_mode)) isSocket = true;
        }
        duplicate(reader, input);
        duplicate(writer, output);
        ingress->io = &io;
    }

    void start() {
        sender = std::jthread([this] { sendLoop(); });
        const auto weak = weak_from_this();
        channel->startAsync([gate = std::weak_ptr(ingress), weak](Packet packet) {
            if (const auto queue = gate.lock()) {
                std::lock_guard lock(queue->mutex);
                if (!queue->io) return;
                const auto cost = packet.payload.size() + sizeof(Packet);
                if (cost > receiveBudget - queue->reserved) {
                    asio::post(*queue->io, [weak] {
                        if (auto stream = weak.lock()) stream->finish("SSH receive queue limit exceeded");
                    });
                    queue->io = nullptr;
                    return;
                }
                queue->reserved += cost;
                asio::post(*queue->io, [weak, packet = std::move(packet), cost]() mutable {
                    if (auto stream = weak.lock(); stream && !stream->done) {
                        stream->receive(std::move(packet), cost);
                    }
                });
            }
        }, [gate = std::weak_ptr(ingress), weak](std::string) {
            if (const auto queue = gate.lock()) {
                std::lock_guard lock(queue->mutex);
                if (queue->io) {
                    asio::post(*queue->io, [weak] {
                        if (auto stream = weak.lock(); stream && !stream->done) stream->transportClosed("SSH transport closed before EOF");
                    });
                    queue->io = nullptr;
                }
            }
        });
        read();
        keepalive();
    }

    void read() {
        if (done || ending || inputEof || reading || dataOutstanding >= sendReadAhead ||
            (acknowledgesDelivery && dataSent - dataAcknowledged >= deliveryWindow)) return;
        reading = true;
        reader.async_read_some(asio::buffer(buffer), [self = shared_from_this()](auto error, std::size_t size) {
            self->reading = false;
            if (self->done || self->ending) return;
            if (size > 0) {
                ++self->dataOutstanding;
                ++self->dataSent;
                self->enqueue(makePacket(MsgType::TunnelData, sshTunnelId,
                    {self->buffer.data(), self->buffer.data() + size}));
            }
            if (error == asio::error::eof) {
                self->inputEof = true;
                self->enqueue(makePacket(MsgType::TunnelEof, sshTunnelId, {}));
                self->completeIfDrained();
            } else if (error) {
                self->finish("Read SSH stream: " + error.message());
            } else {
                self->read();
            }
        });
    }

    void enqueue(Packet packet) {
        if (done || ending) return;
        bool full;
        {
            std::lock_guard lock(sendMutex);
            full = outgoing.size() >= maxQueuedControl + sendReadAhead;
            if (!full) outgoing.push_back(std::move(packet));
        }
        if (full) finish("SSH send queue limit exceeded");
        else sendReady.notify_one();
    }

    void sendLoop() {
        const auto weak = weak_from_this();
        try {
            for (;;) {
                Packet packet;
                {
                    std::unique_lock lock(sendMutex);
                    sendReady.wait(lock, [this] { return senderStopped || pendingAck || !outgoing.empty(); });
                    if (senderStopped) return;
                    if (pendingAck) {
                        // Sequence 1 distinguishes delivery credits from keepalive echoes.
                        const auto bytes = encodeHeartbeat(*pendingAck);
                        packet = makePacket(MsgType::Pong, sshTunnelId, {bytes.begin(), bytes.end()});
                        pendingAck.reset();
                    } else {
                        packet = std::move(outgoing.front());
                        outgoing.pop_front();
                    }
                }
                channel->sendPacket(packet);
                if (packet.header.type == MsgType::TunnelClose) {
                    channel->close();
                    break;
                }
                if (packet.header.type == MsgType::TunnelData) {
                    asio::post(io, [weak] {
                        if (auto self = weak.lock(); self && !self->done) {
                            --self->dataOutstanding;
                            self->read();
                        }
                    });
                }
            }
            asio::post(io, [weak] {
                if (auto self = weak.lock()) self->finish({});
            });
        } catch (const std::exception& error) {
            asio::post(io, [weak, reason = std::string(error.what())] {
                if (auto self = weak.lock(); self && !self->done) {
                    if (self->ending) self->finish({});
                    else self->transportClosed("Send SSH tunnel packet: " + reason);
                }
            });
        }
    }

    void receive(Packet packet, std::size_t cost) {
        const auto type = packet.header.type;
        if (type == MsgType::TunnelData) {
            if (outputEof) {
                finish("SSH data after EOF");
                return;
            }
            if (!packet.payload.empty()) {
                incoming.push_back({std::move(packet.payload), cost});
                write();
                return;
            }
        } else if (type == MsgType::TunnelEof) {
            outputEof = true;
            write();
        } else if (type == MsgType::TunnelClose) {
            transportClosed({});
        } else if ((type == MsgType::Ping || type == MsgType::Pong) && packet.payload.size() == 8) {
            if (type == MsgType::Ping) {
                enqueue(makePacket(MsgType::Pong, packet.header.seq_or_ts, std::move(packet.payload)));
            } else if (acknowledgesDelivery && packet.header.seq_or_ts == sshTunnelId) {
                const auto delivered = decodeHeartbeat(packet.payload);
                if (delivered < dataAcknowledged || delivered > dataSent) {
                    finish("Invalid SSH delivery acknowledgment");
                } else {
                    dataAcknowledged = delivered;
                    read();
                    completeIfDrained();
                }
            }
        } else {
            finish("Invalid SSH tunnel message");
        }
        release(cost);
    }

    void release(std::size_t cost) {
        std::lock_guard lock(ingress->mutex);
        ingress->reserved -= cost;
    }

    void write() {
        if (done || writing || ending) return;
        if (incoming.empty()) {
            if (!outputEof || outputClosed) return;
            outputClosed = true;
            if (isSocket) ::shutdown(writer.native_handle(), SHUT_WR);
            asio::error_code ignored;
            writer.close(ignored);
            completeIfDrained();
            return;
        }
        writing = true;
        asio::async_write(writer, asio::buffer(incoming.front().bytes),
            [self = shared_from_this()](auto error, std::size_t) {
                self->writing = false;
                if (self->done) return;
                if (error) {
                    if (error == asio::error::broken_pipe) self->closeGracefully();
                    else self->finish("Write SSH stream: " + error.message());
                    return;
                }
                self->release(self->incoming.front().cost);
                self->incoming.pop_front();
                if (self->acknowledgesDelivery) {
                    {
                        std::lock_guard lock(self->sendMutex);
                        self->pendingAck = ++self->dataDelivered;
                    }
                    self->sendReady.notify_one();
                }
                self->write();
            });
    }

    void keepalive() {
        if (done || ending) return;
        timer.expires_after(tunnelKeepaliveInterval);
        timer.async_wait([self = shared_from_this()](auto error) {
            if (error || self->done || self->ending) return;
            const auto stamp = encodeHeartbeat(session::monotonicUs());
            self->enqueue(makePacket(MsgType::Ping, 0, {stamp.begin(), stamp.end()}));
            self->keepalive();
        });
    }

    void transportClosed(std::string reason) {
        peerClosed = true;
        // EOF already received: flush all prior bytes before reporting closure.
        if (outputEof && !outputClosed) return;
        finish(outputEof || ending ? std::string{} : std::move(reason));
    }

    void completeIfDrained() {
        if (!outputClosed) return;
        if (peerClosed) finish({});
        else if (inputEof && (!acknowledgesDelivery || dataAcknowledged == dataSent)) closeGracefully();
    }

    void closeGracefully() {
        if (done || ending) return;
        enqueue(makePacket(MsgType::TunnelClose, sshTunnelId, {}));
        if (done) return;
        ending = true;
        asio::error_code ignored;
        reader.close(ignored);
        // A blocked send must not trap a proxy whose downstream pipe has closed.
        timer.expires_after(std::chrono::seconds(1));
        timer.async_wait([self = shared_from_this()](auto error) {
            if (!error) self->finish({});
        });
    }

    void finish(std::string error) {
        if (done) return;
        done = true;
        {
            std::lock_guard lock(ingress->mutex);
            ingress->io = nullptr;
        }
        timer.cancel();
        asio::error_code ignored;
        reader.close(ignored);
        writer.close(ignored);
        {
            std::lock_guard lock(sendMutex);
            senderStopped = true;
        }
        channel->cancel();
        sendReady.notify_one();
        if (sender.joinable()) sender.join();
        finished(std::move(error));
    }

    struct Incoming {
        std::vector<std::uint8_t> bytes;
        std::size_t cost;
    };

    asio::io_context& io;
    std::shared_ptr<IChannel> channel;
    asio::posix::stream_descriptor reader, writer;
    asio::steady_timer timer;
    bool isSocket;
    bool acknowledgesDelivery;
    Finished finished;
    std::shared_ptr<Ingress> ingress = std::make_shared<Ingress>();
    std::array<std::uint8_t, tunnelMaxChunkSize> buffer{};
    std::deque<Incoming> incoming;
    std::size_t dataOutstanding{};
    std::uint64_t dataSent{}, dataAcknowledged{}, dataDelivered{};
    bool reading{}, writing{}, inputEof{}, outputEof{}, outputClosed{}, peerClosed{}, ending{}, done{};
    std::mutex sendMutex;
    std::condition_variable sendReady;
    std::deque<Packet> outgoing;
    std::optional<std::uint64_t> pendingAck;
    bool senderStopped{};
    std::jthread sender;
};

TunnelStream::TunnelStream(asio::io_context& io, std::shared_ptr<IChannel> channel, int input, int output,
                           bool socketOutput, bool deliveryAcknowledgments, Finished finished)
    : impl_(std::make_shared<Impl>(io, std::move(channel), input, output, socketOutput, deliveryAcknowledgments,
                                   std::move(finished))) {}
TunnelStream::~TunnelStream() = default;
void TunnelStream::start() {
    const auto state = impl_;
    try {
        state->start();
    } catch (...) {
        state->finish("Cannot start SSH tunnel data stream");
        throw;
    }
}
void TunnelStream::stop() {
    const auto state = impl_;
    state->finish({});
}

} // namespace lanremote::ssh
