#pragma once

#include <asio/ssl/context.hpp>
#include <filesystem>
#include <string>

namespace lanremote {

class TlsContext {
public:
    explicit TlsContext(std::filesystem::path identity_directory);

    std::string getCertFingerprintSha256() const;
    const std::filesystem::path& certificatePath() const noexcept { return certificate_; }
    const std::filesystem::path& privateKeyPath() const noexcept { return private_key_; }
    asio::ssl::context createServerContext() const;
    asio::ssl::context createClientContext() const;
    static std::string getPeerFingerprintSha256(const SSL* ssl);

private:
    asio::ssl::context createContext(bool server) const;
    std::filesystem::path certificate_;
    std::filesystem::path private_key_;
};

} // namespace lanremote
