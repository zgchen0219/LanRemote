#include "signal_protocol.hpp"

// The fixed-size SHA context allows HMAC to run without provider allocations
// in the signaling daemon. This file deliberately uses OpenSSL's SHA-256 API.
#define OPENSSL_API_COMPAT 0x10100000L
#include <openssl/crypto.h>
#include <openssl/sha.h>

#include <algorithm>
#include <bit>
#include <cerrno>
#include <fcntl.h>
#include <sys/stat.h>
#include <unistd.h>

namespace lanremote::signal {
namespace {

constexpr std::size_t endpointSize = 19;
constexpr char alphabet[] = "0123456789ABCDEFGHJKMNPQRSTVWXYZ";
constexpr char checkAlphabet[] = "0123456789ABCDEFGHJKMNPQRSTVWXYZ*~$=U";

void put(std::span<std::uint8_t> out, std::uint64_t value) {
    for (auto i = out.rbegin(); i != out.rend(); ++i) {
        *i = static_cast<std::uint8_t>(value);
        value >>= 8;
    }
}

std::uint64_t get(std::span<const std::uint8_t> in) {
    std::uint64_t value{};
    for (const auto byte : in) value = (value << 8) | byte;
    return value;
}

std::array<std::uint8_t, tagSize> tag(std::span<const std::uint8_t> key, std::span<const std::uint8_t> message) {
    std::array<std::uint8_t, SHA256_CBLOCK> padding;
    padding.fill(0x36);
    for (std::size_t i = 0; i < key.size(); ++i) padding[i] ^= key[i];
    SHA256_CTX ctx{};
    std::array<std::uint8_t, SHA256_DIGEST_LENGTH> digest;
    SHA256_Init(&ctx);
    SHA256_Update(&ctx, padding.data(), padding.size());
    SHA256_Update(&ctx, message.data(), message.size());
    SHA256_Final(digest.data(), &ctx);
    for (auto& byte : padding) byte ^= 0x36 ^ 0x5c;
    SHA256_Init(&ctx);
    SHA256_Update(&ctx, padding.data(), padding.size());
    SHA256_Update(&ctx, digest.data(), digest.size());
    SHA256_Final(digest.data(), &ctx);
    std::array<std::uint8_t, tagSize> result;
    std::copy_n(digest.begin(), result.size(), result.begin());
    OPENSSL_cleanse(padding.data(), padding.size());
    OPENSSL_cleanse(digest.data(), digest.size());
    OPENSSL_cleanse(&ctx, sizeof(ctx));
    return result;
}

void putEndpoint(std::span<std::uint8_t> out, const Endpoint& endpoint) {
    out[0] = endpoint.family;
    std::ranges::copy(endpoint.address, out.begin() + 1);
    put(out.subspan(17, 2), endpoint.port);
}

bool getEndpoint(std::span<const std::uint8_t> in, Endpoint& endpoint) {
    if (in.size() < endpointSize || (in[0] != 4 && in[0] != 6)) return false;
    endpoint.family = in[0];
    std::copy_n(in.begin() + 1, 16, endpoint.address.begin());
    endpoint.port = static_cast<std::uint16_t>(get(in.subspan(17, 2)));
    return endpoint.port != 0 && (endpoint.family != 4 ||
        std::ranges::all_of(std::span(endpoint.address).subspan(4), [](auto byte) { return byte == 0; }));
}

bool padded(std::span<const std::uint8_t> input, std::size_t contents) {
    return input.size() == std::max(contents, minPayload) &&
        std::ranges::all_of(input.subspan(contents), [](auto byte) { return byte == 0; });
}

char upper(char c) { return c >= 'a' && c <= 'z' ? static_cast<char>(c - 'a' + 'A') : c; }

int digit(char c, std::span<const char> symbols) {
    const auto index = std::ranges::find(symbols, upper(c)) - symbols.begin();
    return index == static_cast<std::ptrdiff_t>(symbols.size()) ? -1 : static_cast<int>(index);
}

constexpr auto dataAlphabet = std::span(alphabet).first(32);
constexpr auto checksumAlphabet = std::span(checkAlphabet).first(37);

bool validNat(NatType nat, std::int16_t stride) {
    return static_cast<std::uint8_t>(nat) <= static_cast<std::uint8_t>(NatType::Symmetric) &&
        (nat == NatType::Symmetric || stride == 0);
}

} // namespace

Datagram encode(const Key& key, const Message& message) {
    if (message.payload.size() > maxPayload) return {};
    Datagram datagram;
    const auto size = std::max(message.payload.size(), minPayload);
    const auto out = std::span(datagram.bytes);
    out[0] = signalMagic;
    out[1] = 1;
    out[2] = static_cast<std::uint8_t>(message.op);
    out[3] = message.flags;
    put(out.subspan(4, 4), message.seq);
    put(out.subspan(8, 8), message.timestamp);
    std::ranges::copy(message.sender, out.begin() + 16);
    put(out.subspan(48, 2), size);
    std::ranges::copy(message.payload, out.begin() + headerSize);
    const auto authenticated = out.first(headerSize + size);
    std::ranges::copy(tag(key, authenticated), out.begin() + authenticated.size());
    datagram.size = authenticated.size() + tagSize;
    return datagram;
}

bool decode(const Key& key, std::span<const std::uint8_t> data, std::uint64_t now, Message& message) {
    if (data.size() < headerSize + minPayload + tagSize || data.size() > maxDatagram ||
        data[0] != signalMagic || data[1] != 1 || data[2] < 1 || data[2] > 9 || data[3] != 0) return false;
    const auto timestamp = get(data.subspan(8, 8));
    const auto size = get(data.subspan(48, 2));
    if ((timestamp > now ? timestamp - now : now - timestamp) > 60 ||
        size != data.size() - headerSize - tagSize) return false;
    const auto expected = tag(key, data.first(headerSize + size));
    if (CRYPTO_memcmp(expected.data(), data.last(tagSize).data(), tagSize) != 0) return false;
    message.op = static_cast<Op>(data[2]);
    message.flags = data[3];
    message.seq = static_cast<std::uint32_t>(get(data.subspan(4, 4)));
    message.timestamp = timestamp;
    std::copy_n(data.begin() + 16, message.sender.size(), message.sender.begin());
    message.payload = data.subspan(headerSize, size);
    return true;
}

Datagram encodeRegistration(const Registration& value) {
    Datagram out;
    if (value.count > value.privateEndpoints.size() || value.globalCount > value.globalEndpoints.size() ||
        !validNat(value.nat, value.stride)) return out;
    out.bytes[0] = static_cast<std::uint8_t>(value.nat);
    put(std::span(out.bytes).subspan(1, 2), static_cast<std::uint16_t>(value.stride));
    out.bytes[3] = value.count;
    out.bytes[4] = value.globalCount;
    std::size_t offset = 5;
    const auto append = [&](std::span<const Endpoint> candidates) {
        for (const auto& candidate : candidates) {
            putEndpoint(std::span(out.bytes).subspan(offset, endpointSize), candidate);
            offset += endpointSize;
        }
    };
    append(std::span(value.privateEndpoints).first(value.count));
    append(std::span(value.globalEndpoints).first(value.globalCount));
    out.size = offset;
    return out;
}

bool decodeRegistration(std::span<const std::uint8_t> data, Registration& value) {
    if (data.size() < 5 || data[3] > value.privateEndpoints.size() || data[4] > value.globalEndpoints.size() ||
        !padded(data, 5 + (data[3] + data[4]) * endpointSize)) return false;
    value.nat = static_cast<NatType>(data[0]);
    value.stride = std::bit_cast<std::int16_t>(static_cast<std::uint16_t>(get(data.subspan(1, 2))));
    value.count = data[3];
    value.globalCount = data[4];
    if (!validNat(value.nat, value.stride)) return false;
    std::size_t offset = 5;
    const auto read = [&](std::span<Endpoint> candidates, auto valid) {
        for (auto& candidate : candidates) {
            if (!getEndpoint(data.subspan(offset, endpointSize), candidate) || !valid(candidate)) return false;
            offset += endpointSize;
        }
        return true;
    };
    return read(std::span(value.privateEndpoints).first(value.count), isPrivateV4) &&
           read(std::span(value.globalEndpoints).first(value.globalCount), isGlobalV6);
}

Datagram encodeObserved(const Endpoint& endpoint) {
    Datagram out;
    putEndpoint(out.bytes, endpoint);
    out.size = endpointSize;
    return out;
}

bool decodeObserved(std::span<const std::uint8_t> data, Endpoint& endpoint) {
    return padded(data, endpointSize) && getEndpoint(data, endpoint);
}

Datagram encodeTarget(const Target& target) {
    Datagram out;
    out.bytes[0] = static_cast<std::uint8_t>(target.kind);
    if (target.kind == Target::Kind::Full) {
        std::ranges::copy(target.fingerprint, out.bytes.begin() + 1);
        out.size = 1 + target.fingerprint.size();
    } else if (target.kind == Target::Kind::Short) {
        std::ranges::copy(target.shortId, out.bytes.begin() + 1);
        out.size = 1 + target.shortId.size();
    }
    return out;
}

bool decodeTarget(std::span<const std::uint8_t> data, Target& target) {
    if (data.empty()) return false;
    target.kind = static_cast<Target::Kind>(data[0]);
    if (target.kind == Target::Kind::Full && padded(data, 1 + target.fingerprint.size())) {
        std::copy_n(data.begin() + 1, target.fingerprint.size(), target.fingerprint.begin());
        return true;
    }
    if (target.kind == Target::Kind::Short && padded(data, 1 + target.shortId.size())) {
        return parseShortId({reinterpret_cast<const char*>(data.data() + 1), target.shortId.size()}, target.shortId);
    }
    return false;
}

Datagram encodeCommand(const PunchCommand& command) {
    Datagram out;
    if (command.count > command.endpoints.size() || !validNat(command.nat, command.stride)) return out;
    std::ranges::copy(command.nonce, out.bytes.begin());
    std::ranges::copy(command.peer, out.bytes.begin() + command.nonce.size());
    out.bytes[40] = static_cast<std::uint8_t>(command.nat);
    put(std::span(out.bytes).subspan(41, 2), static_cast<std::uint16_t>(command.stride));
    out.bytes[43] = command.count;
    for (unsigned i = 0; i < command.count; ++i) {
        putEndpoint(std::span(out.bytes).subspan(44 + i * endpointSize), command.endpoints[i]);
    }
    out.size = 44 + command.count * endpointSize;
    return out;
}

bool decodeCommand(std::span<const std::uint8_t> data, PunchCommand& command) {
    if (data.size() < 44 || data[43] > command.endpoints.size() || !padded(data, 44 + data[43] * endpointSize)) return false;
    std::copy_n(data.begin(), command.nonce.size(), command.nonce.begin());
    std::copy_n(data.begin() + command.nonce.size(), command.peer.size(), command.peer.begin());
    command.nat = static_cast<NatType>(data[40]);
    command.stride = std::bit_cast<std::int16_t>(static_cast<std::uint16_t>(get(data.subspan(41, 2))));
    command.count = data[43];
    if (!validNat(command.nat, command.stride)) return false;
    for (unsigned i = 0; i < command.count; ++i) {
        if (!getEndpoint(data.subspan(44 + i * endpointSize), command.endpoints[i])) return false;
    }
    return true;
}

Datagram encodeRelayGrant(const RelayGrant& grant) {
    Datagram out;
    if (grant.role != 1 && grant.role != 2) return out;
    std::ranges::copy(grant.peer, out.bytes.begin());
    std::ranges::copy(grant.sessionId, out.bytes.begin() + 32);
    std::ranges::copy(grant.token, out.bytes.begin() + 40);
    out.bytes[48] = grant.role;
    put(std::span(out.bytes).subspan(49, 4), grant.maxKbps);
    out.size = 53;
    return out;
}

bool decodeRelayGrant(std::span<const std::uint8_t> data, RelayGrant& grant) {
    if (data.size() < 53 || !padded(data, 53) || (data[48] != 1 && data[48] != 2)) return false;
    std::copy_n(data.begin(), grant.peer.size(), grant.peer.begin());
    std::copy_n(data.begin() + 32, grant.sessionId.size(), grant.sessionId.begin());
    std::copy_n(data.begin() + 40, grant.token.size(), grant.token.begin());
    grant.role = data[48];
    grant.maxKbps = static_cast<std::uint32_t>(get(data.subspan(49, 4)));
    return true;
}

bool parseFingerprint(std::span<const char> hex, Fingerprint& fingerprint) {
    if (hex.size() != 2 * fingerprint.size()) return false;
    constexpr auto symbols = std::span("0123456789ABCDEF").first(16);
    for (std::size_t i = 0; i < fingerprint.size(); ++i) {
        const int high = digit(hex[2 * i], symbols);
        const int low = digit(hex[2 * i + 1], symbols);
        if (high < 0 || low < 0) return false;
        fingerprint[i] = static_cast<std::uint8_t>(16 * high + low);
    }
    return true;
}

ShortId shortId(const Fingerprint& fingerprint) {
    ShortId id;
    auto prefix = get(std::span(fingerprint).first(6)) >> 3;
    id.back() = checkAlphabet[prefix % 37];
    for (int i = 8; i >= 0; --i) {
        id[i] = alphabet[prefix & 31];
        prefix >>= 5;
    }
    return id;
}

FormattedId formatId(const ShortId& id) {
    FormattedId result{};
    std::copy_n(id.begin(), 3, result.begin());
    result[3] = '-';
    std::copy_n(id.begin() + 3, 3, result.begin() + 4);
    result[7] = '-';
    std::copy_n(id.begin() + 6, 4, result.begin() + 8);
    return result;
}

bool parseShortId(std::span<const char> text, ShortId& id) {
    if (text.size() != 10 && (text.size() != 12 || text[3] != '-' || text[7] != '-')) return false;
    ShortId result{};
    unsigned remainder = 0;
    for (unsigned i = 0; i < result.size(); ++i) {
        const auto source = i + (text.size() == 12 ? (i >= 3) + (i >= 6) : 0);
        auto c = upper(text[source]);
        if (c == 'O') c = '0';
        if (c == 'I' || c == 'L') c = '1';
        if (i == 9) {
            if (digit(c, checksumAlphabet) != static_cast<int>(remainder)) return false;
        } else {
            const auto decoded = digit(c, dataAlphabet);
            if (decoded < 0) return false;
            remainder = (remainder * 32 + decoded) % 37;
        }
        result[i] = c;
    }
    id = result;
    return true;
}

bool isPrivateV4(const Endpoint& endpoint) {
    const auto& ip = endpoint.address;
    return endpoint.family == 4 && endpoint.port &&
        (ip[0] == 10 || (ip[0] == 172 && (ip[1] & 0xf0) == 16) || (ip[0] == 192 && ip[1] == 168));
}

bool isGlobalV6(const Endpoint& endpoint) {
    return endpoint.family == 6 && endpoint.port && (endpoint.address[0] & 0xe0) == 0x20;
}

PunchPacket encodePunch(std::uint8_t magic, const Nonce& nonce, const Fingerprint& sender, const Fingerprint& target) {
    PunchPacket result{};
    result[0] = magic;
    result[1] = 1;
    std::ranges::copy(nonce, result.begin() + 2);
    std::ranges::copy(sender, result.begin() + 10);
    std::array<std::uint8_t, 64> identities{};
    std::ranges::copy(sender, identities.begin());
    std::ranges::copy(target, identities.begin() + sender.size());
    std::ranges::copy(tag(nonce, identities), result.end() - tagSize);
    return result;
}

bool authenticatePunch(std::span<const std::uint8_t> packet, const Nonce& nonce,
                       const Fingerprint& sender, const Fingerprint& target) {
    if (packet.size() != punchSize || (packet[0] != pingMagic && packet[0] != pongMagic) || packet[1] != 1 ||
        !std::ranges::equal(packet.subspan(2, 8), nonce) ||
        !std::ranges::equal(packet.subspan(10, 32), sender)) return false;
    const auto expected = encodePunch(packet[0], nonce, sender, target);
    return CRYPTO_memcmp(packet.last(tagSize).data(), expected.data() + punchSize - tagSize, tagSize) == 0;
}

const char* readKeyFile(const char* path, Key& key) {
    const int fd = open(path, O_RDONLY | O_CLOEXEC | O_NOFOLLOW | O_NONBLOCK);
    if (fd < 0) return "Cannot open the PSK file";
    struct stat status{};
    const bool valid = fstat(fd, &status) == 0 && S_ISREG(status.st_mode) &&
        (status.st_mode & (S_IRWXG | S_IRWXO)) == 0 && status.st_size == static_cast<off_t>(key.size());
    std::size_t offset = 0;
    if (valid) {
        while (offset < key.size()) {
            const auto bytes = read(fd, key.data() + offset, key.size() - offset);
            if (bytes < 0 && errno == EINTR) continue;
            if (bytes <= 0) break;
            offset += static_cast<std::size_t>(bytes);
        }
    }
    close(fd);
    if (offset == key.size()) return nullptr;
    OPENSSL_cleanse(key.data(), key.size());
    return "The PSK file must contain exactly 32 raw bytes and be accessible only to its owner";
}

} // namespace lanremote::signal
