#pragma once

#include "net/channel.hpp"

#include <asio/io_context.hpp>
#include <functional>
#include <memory>
#include <string>

namespace lanremote::ssh {

// Both endpoints are duplicated. All methods except destruction run on io.
class TunnelStream {
public:
    using Finished = std::function<void(std::string)>;

    TunnelStream(asio::io_context& io, std::shared_ptr<IChannel> channel, int input, int output,
                 bool socketOutput, bool deliveryAcknowledgments, Finished finished);
    ~TunnelStream();
    void start();
    void stop();

private:
    struct Impl;
    std::shared_ptr<Impl> impl_;
};

} // namespace lanremote::ssh
