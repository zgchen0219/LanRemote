#include "net/tls_context.hpp"

#include <array>
#include <cerrno>
#include <cstdio>
#include <memory>
#include <stdexcept>
#include <system_error>
#include <vector>

#include <fcntl.h>
#include <openssl/err.h>
#include <openssl/pem.h>
#include <openssl/rand.h>
#include <sys/file.h>
#include <sys/stat.h>
#include <unistd.h>

namespace lanremote {
namespace {

[[noreturn]] void sslError(const char* action) {
    std::array<char, 256> detail{};
    ERR_error_string_n(ERR_get_error(), detail.data(), detail.size());
    throw std::runtime_error(std::string(action) + ": " + detail.data());
}

[[noreturn]] void fileError(const char* action) {
    throw std::system_error(errno, std::generic_category(), action);
}

class IdentityLock {
public:
    explicit IdentityLock(const std::filesystem::path& path)
        : descriptor_(::open(path.c_str(), O_CREAT | O_RDWR | O_CLOEXEC | O_NOFOLLOW, 0600)) {
        if (descriptor_ < 0) {
            fileError("Open identity lock");
        }
        int result;
        do {
            result = ::flock(descriptor_, LOCK_EX);
        } while (result != 0 && errno == EINTR);
        if (result != 0) {
            const std::error_code error(errno, std::generic_category());
            ::close(descriptor_);
            throw std::system_error(error, "Lock identity directory");
        }
    }

    ~IdentityLock() { ::close(descriptor_); }
    IdentityLock(const IdentityLock&) = delete;
    IdentityLock& operator=(const IdentityLock&) = delete;

private:
    int descriptor_;
};

struct FileCloser {
    void operator()(std::FILE* file) const { std::fclose(file); }
};
using File = std::unique_ptr<std::FILE, FileCloser>;

void writePem(const std::filesystem::path& path, auto write) {
    const auto pattern = path.string() + ".XXXXXX";
    std::vector<char> temporary(pattern.begin(), pattern.end());
    temporary.push_back('\0');
    const int fd = ::mkstemp(temporary.data());
    if (fd < 0) {
        fileError("Create private identity file");
    }
    try {
        File file(::fdopen(fd, "wb"));
        if (!file) {
            const std::error_code error(errno, std::generic_category());
            ::close(fd);
            throw std::system_error(error, "Open PEM stream");
        }
        if (::fchmod(fd, 0600) != 0) {
            fileError("Restrict identity file permissions");
        }
        if (write(file.get()) != 1) {
            sslError("Write PEM");
        }
        if (std::fflush(file.get()) != 0 || ::fsync(fd) != 0 || std::fclose(file.release()) != 0) {
            fileError("Flush identity file");
        }
        std::filesystem::rename(temporary.data(), path);
    } catch (...) {
        ::unlink(temporary.data());
        throw;
    }
}

void generateIdentity(const std::filesystem::path& certificate, const std::filesystem::path& keyPath) {
    const std::unique_ptr<EVP_PKEY, decltype(&EVP_PKEY_free)> key(
        EVP_PKEY_Q_keygen(nullptr, nullptr, "EC", "prime256v1"), EVP_PKEY_free);
    const std::unique_ptr<X509, decltype(&X509_free)> cert(X509_new(), X509_free);
    std::array<unsigned char, 16> serial{};
    if (!key || !cert || RAND_bytes(serial.data(), static_cast<int>(serial.size())) != 1) {
        sslError("Allocate TLS identity");
    }
    serial[0] = (serial[0] & 0x7f) | 1;
    auto* name = X509_get_subject_name(cert.get());
    constexpr unsigned char commonName[] = "LanRemote";
    if (!name || X509_set_version(cert.get(), 2) != 1 ||
        ASN1_STRING_set(X509_get_serialNumber(cert.get()), serial.data(), serial.size()) != 1 ||
        !X509_gmtime_adj(X509_getm_notBefore(cert.get()), -300) ||
        !X509_gmtime_adj(X509_getm_notAfter(cert.get()), 10L * 365 * 24 * 60 * 60) ||
        X509_NAME_add_entry_by_txt(name, "CN", MBSTRING_ASC, commonName, -1, -1, 0) != 1 ||
        X509_set_issuer_name(cert.get(), name) != 1 || X509_set_pubkey(cert.get(), key.get()) != 1 ||
        X509_sign(cert.get(), key.get(), EVP_sha256()) <= 0) {
        sslError("Generate self-signed certificate");
    }
    writePem(keyPath, [&key](std::FILE* file) {
        return PEM_write_PrivateKey(file, key.get(), nullptr, nullptr, 0, nullptr, nullptr);
    });
    writePem(certificate, [&cert](std::FILE* file) { return PEM_write_X509(file, cert.get()); });
}

std::string fingerprint(const X509* certificate) {
    std::array<unsigned char, 32> bytes{};
    unsigned int length{};
    if (X509_digest(certificate, EVP_sha256(), bytes.data(), &length) != 1 || length != bytes.size()) {
        sslError("Hash TLS certificate");
    }

    constexpr std::string_view hex = "0123456789abcdef";
    std::string result;
    result.reserve(bytes.size() * 2);
    for (const auto byte : bytes) {
        result.push_back(hex[byte >> 4]);
        result.push_back(hex[byte & 0xf]);
    }
    return result;
}

} // namespace

TlsContext::TlsContext(std::filesystem::path identity_directory)
    : certificate_(identity_directory / "cert.pem"), private_key_(identity_directory / "key.pem") {
    std::filesystem::create_directories(identity_directory);
    const IdentityLock lock(identity_directory / ".identity.lock");
    if (!std::filesystem::exists(certificate_)) {
        generateIdentity(certificate_, private_key_);
    }
    // Validate the saved pair during construction, including identities from prior runs.
    static_cast<void>(createClientContext());
}

std::string TlsContext::getCertFingerprintSha256() const {
    const File file(std::fopen(certificate_.c_str(), "rb"));
    if (!file) {
        fileError("Read certificate file");
    }
    const std::unique_ptr<X509, decltype(&X509_free)> cert(
        PEM_read_X509(file.get(), nullptr, nullptr, nullptr), X509_free);
    if (!cert) {
        sslError("Read TLS certificate");
    }
    return fingerprint(cert.get());
}

asio::ssl::context TlsContext::createContext(bool server) const {
    asio::ssl::context context(server ? asio::ssl::context::tls_server : asio::ssl::context::tls_client);
    auto* native = context.native_handle();
    if (SSL_CTX_set_min_proto_version(native, TLS1_3_VERSION) != 1 ||
        SSL_CTX_set_max_proto_version(native, TLS1_3_VERSION) != 1) {
        sslError("Require TLS 1.3");
    }
    context.use_certificate_chain_file(certificate_.string());
    context.use_private_key_file(private_key_.string(), asio::ssl::context::pem);
    if (SSL_CTX_check_private_key(native) != 1) {
        sslError("Check TLS private key");
    }
    // Both sides present a certificate. Trust is checked against the caller's pin in transport.
    context.set_verify_mode(asio::ssl::verify_peer | asio::ssl::verify_fail_if_no_peer_cert);
    context.set_verify_callback([](bool, asio::ssl::verify_context&) { return true; });
    return context;
}

asio::ssl::context TlsContext::createServerContext() const { return createContext(true); }
asio::ssl::context TlsContext::createClientContext() const { return createContext(false); }

std::string TlsContext::getPeerFingerprintSha256(const SSL* ssl) {
    const std::unique_ptr<X509, decltype(&X509_free)> cert(SSL_get1_peer_certificate(ssl), X509_free);
    if (!cert) {
        throw std::runtime_error("Peer did not present a TLS certificate");
    }
    return fingerprint(cert.get());
}

} // namespace lanremote
