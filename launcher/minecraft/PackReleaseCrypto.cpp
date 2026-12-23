// SPDX-License-Identifier: GPL-3.0-only

#include "PackReleaseCrypto.h"

#include "ManagedPackBundle.h"

#include <QFile>
#include <QFileInfo>
#include <QRegularExpression>
#include <QSaveFile>
#include <QtEndian>
#include <array>
#include <memory>
#include <openssl/evp.h>
#include <openssl/kdf.h>
#include <openssl/rand.h>

namespace PackReleaseCrypto {
namespace {
constexpr int KeySize = 32;
constexpr int SignatureSize = 64;
constexpr int SaltSize = 32;
constexpr int NonceSize = 12;
constexpr int TagSize = 16;
constexpr int HeaderSize = 5 + SaltSize + NonceSize;
constexpr int EnvelopeOverhead = HeaderSize + TagSize;
constexpr qint64 MaxCounter = 9007199254740991LL;
constexpr qsizetype MaxRecordPayload = 12 * 1024;

using Key = std::unique_ptr<EVP_PKEY, decltype(&EVP_PKEY_free)>;
using SignatureContext = std::unique_ptr<EVP_MD_CTX, decltype(&EVP_MD_CTX_free)>;
using Cipher = std::unique_ptr<EVP_CIPHER_CTX, decltype(&EVP_CIPHER_CTX_free)>;

const unsigned char* bytes(const QByteArray& data)
{
    return reinterpret_cast<const unsigned char*>(data.constData());
}

unsigned char* bytes(QByteArray& data)
{
    return reinterpret_cast<unsigned char*>(data.data());
}

QByteArray randomBytes(int size)
{
    QByteArray result(size, Qt::Uninitialized);
    return RAND_bytes(bytes(result), size) == 1 ? result : QByteArray{};
}

Key privateKey(const QByteArray& seed)
{
    return Key(seed.size() == KeySize ? EVP_PKEY_new_raw_private_key(EVP_PKEY_ED25519, nullptr, bytes(seed), KeySize) : nullptr,
               EVP_PKEY_free);
}

QByteArray recordMessage(const QByteArray& payload)
{
    return QByteArray("CLMC release v1") + '\0' + payload;
}

bool configureCipher(EVP_CIPHER_CTX* cipher, const QByteArray& header, const QByteArray& readKey, const Identity& identity, bool encrypt)
{
    static const QRegularExpression packId(R"(\A[0-9a-f]{32}\z)");
    if (!cipher || header.size() != HeaderSize || !header.startsWith("CLPK1") || readKey.size() != KeySize ||
        !packId.match(identity.packId).hasMatch() || identity.generation < 1 || identity.generation > MaxCounter ||
        identity.revision < 1 || identity.revision > MaxCounter)
        return false;

    const auto* salt = bytes(header) + 5;
    const auto* nonce = salt + SaltSize;
    static constexpr unsigned char info[] = "CLMC pack key v1";
    std::array<unsigned char, KeySize> key;
    size_t length = key.size();
    const std::unique_ptr<EVP_PKEY_CTX, decltype(&EVP_PKEY_CTX_free)> hkdf(EVP_PKEY_CTX_new_id(EVP_PKEY_HKDF, nullptr),
                                                                        EVP_PKEY_CTX_free);
    const bool initialized = hkdf && EVP_PKEY_derive_init(hkdf.get()) == 1 &&
                             EVP_PKEY_CTX_set_hkdf_md(hkdf.get(), EVP_sha256()) == 1 &&
                             EVP_PKEY_CTX_set1_hkdf_salt(hkdf.get(), salt, SaltSize) == 1 &&
                             EVP_PKEY_CTX_set1_hkdf_key(hkdf.get(), bytes(readKey), KeySize) == 1 &&
                             EVP_PKEY_CTX_add1_hkdf_info(hkdf.get(), info, sizeof(info) - 1) == 1 &&
                             EVP_PKEY_derive(hkdf.get(), key.data(), &length) == 1 && length == key.size() &&
                             EVP_CipherInit_ex(cipher, EVP_chacha20_poly1305(), nullptr, key.data(), nonce, encrypt) == 1;
    OPENSSL_cleanse(key.data(), key.size());
    if (!initialized)
        return false;

    auto aad = header + QByteArray::fromHex(identity.packId.toLatin1());
    std::array<char, 16> counters;
    qToBigEndian(static_cast<quint64>(identity.generation), counters.data());
    qToBigEndian(static_cast<quint64>(identity.revision), counters.data() + 8);
    aad.append(counters.data(), counters.size());
    int ignored = 0;
    return EVP_CipherUpdate(cipher, nullptr, &ignored, bytes(aad), static_cast<int>(aad.size())) == 1;
}

bool transform(const QString& source, const QString& destination, const QByteArray& readKey, const Identity& identity, bool encrypt)
{
    const QFileInfo output(destination);
    QFile input(source);
    if (output.exists() || output.isSymLink() || !QFileInfo(source).isFile() || !input.open(QIODevice::ReadOnly))
        return false;
    const auto length = input.size();
    if (encrypt ? length < 1 || length > ManagedPack::MaxBundleSize - EnvelopeOverhead
                : length <= EnvelopeOverhead || length > ManagedPack::MaxBundleSize)
        return false;

    const auto header = encrypt ? QByteArray("CLPK1") + randomBytes(SaltSize + NonceSize) : input.read(HeaderSize);
    Cipher cipher(EVP_CIPHER_CTX_new(), EVP_CIPHER_CTX_free);
    if (!configureCipher(cipher.get(), header, readKey, identity, encrypt))
        return false;

    // Keep unauthenticated plaintext in a private temporary file until tag verification.
    QSaveFile file(destination);
    if (!file.open(QIODevice::WriteOnly) || !file.setPermissions(QFileDevice::ReadOwner | QFileDevice::WriteOwner) ||
        (encrypt && file.write(header) != HeaderSize))
        return false;
    std::array<unsigned char, 64 * 1024 + EVP_MAX_BLOCK_LENGTH> buffer;
    int written = 0;
    auto remaining = encrypt ? length : length - EnvelopeOverhead;
    while (remaining > 0) {
        const auto count = qMin<qint64>(remaining, 64 * 1024);
        const auto chunk = input.read(count);
        if (chunk.size() != count || EVP_CipherUpdate(cipher.get(), buffer.data(), &written, bytes(chunk), static_cast<int>(count)) != 1 ||
            file.write(reinterpret_cast<const char*>(buffer.data()), written) != written)
            return false;
        remaining -= count;
    }

    QByteArray tag = encrypt ? QByteArray(TagSize, Qt::Uninitialized) : input.read(TagSize);
    if (tag.size() != TagSize || !input.atEnd() ||
        (!encrypt && EVP_CIPHER_CTX_ctrl(cipher.get(), EVP_CTRL_AEAD_SET_TAG, TagSize, tag.data()) != 1) ||
        EVP_CipherFinal_ex(cipher.get(), buffer.data(), &written) != 1 ||
        file.write(reinterpret_cast<const char*>(buffer.data()), written) != written)
        return false;
    if (encrypt && (EVP_CIPHER_CTX_ctrl(cipher.get(), EVP_CTRL_AEAD_GET_TAG, TagSize, tag.data()) != 1 || file.write(tag) != TagSize))
        return false;
    return file.commit();
}
}

QByteArray randomKey()
{
    return randomBytes(KeySize);
}

QByteArray publicKey(const QByteArray& seed)
{
    auto key = privateKey(seed);
    QByteArray result(KeySize, Qt::Uninitialized);
    size_t length = KeySize;
    return key && EVP_PKEY_get_raw_public_key(key.get(), bytes(result), &length) == 1 && length == KeySize ? result : QByteArray{};
}

QByteArray signRecord(const QByteArray& payload, const QByteArray& seed)
{
    if (payload.isEmpty() || payload.size() > MaxRecordPayload)
        return {};
    auto key = privateKey(seed);
    SignatureContext context(EVP_MD_CTX_new(), EVP_MD_CTX_free);
    QByteArray signature(SignatureSize, Qt::Uninitialized);
    size_t length = SignatureSize;
    const auto message = recordMessage(payload);
    return key && context && EVP_DigestSignInit(context.get(), nullptr, nullptr, nullptr, key.get()) == 1 &&
                   EVP_DigestSign(context.get(), bytes(signature), &length, bytes(message), message.size()) == 1 && length == SignatureSize
               ? signature
               : QByteArray{};
}

bool verifyRecord(const QByteArray& payload, const QByteArray& signature, const QByteArray& publicKey)
{
    if (payload.isEmpty() || payload.size() > MaxRecordPayload || signature.size() != SignatureSize || publicKey.size() != KeySize)
        return false;
    Key key(EVP_PKEY_new_raw_public_key(EVP_PKEY_ED25519, nullptr, bytes(publicKey), KeySize), EVP_PKEY_free);
    SignatureContext context(EVP_MD_CTX_new(), EVP_MD_CTX_free);
    const auto message = recordMessage(payload);
    return key && context && EVP_DigestVerifyInit(context.get(), nullptr, nullptr, nullptr, key.get()) == 1 &&
           EVP_DigestVerify(context.get(), bytes(signature), SignatureSize, bytes(message), message.size()) == 1;
}

bool encryptAsset(const QString& snapshot, const QString& destination, const QByteArray& readKey, const Identity& identity)
{
    return transform(snapshot, destination, readKey, identity, true);
}

bool decryptAsset(const QString& asset, const QString& destination, const QByteArray& readKey, const Identity& identity)
{
    return transform(asset, destination, readKey, identity, false);
}
}
