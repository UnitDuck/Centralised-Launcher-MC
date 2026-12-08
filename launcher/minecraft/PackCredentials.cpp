// SPDX-License-Identifier: GPL-3.0-only

#include "PackCredentials.h"

#include <QRegularExpression>

#ifdef Q_OS_WIN
#include <windows.h>
#include <wincred.h>
#elif defined(Q_OS_MACOS)
#include <Security/Security.h>
#endif

namespace PackCredentials {
namespace {
#if defined(Q_OS_WIN) || defined(Q_OS_MACOS)
constexpr char Service[] = "io.github.unitduck.CentralisedLauncher";
#endif

#ifdef Q_OS_MACOS
CFMutableDictionaryRef query(const QString& entry)
{
    auto result = CFDictionaryCreateMutable(nullptr, 0, &kCFTypeDictionaryKeyCallBacks, &kCFTypeDictionaryValueCallBacks);
    auto service = CFStringCreateWithCString(nullptr, Service, kCFStringEncodingUTF8);
    auto account = CFStringCreateWithCString(nullptr, entry.toUtf8().constData(), kCFStringEncodingUTF8);
    CFDictionarySetValue(result, kSecClass, kSecClassGenericPassword);
    CFDictionarySetValue(result, kSecAttrService, service);
    CFDictionarySetValue(result, kSecAttrAccount, account);
    CFRelease(account);
    CFRelease(service);
    return result;
}
#endif
}

Status read(const QString& entry, QByteArray& value)
{
    value.clear();
#ifdef Q_OS_WIN
    const auto target = (QString::fromLatin1(Service) + '/' + entry).toStdWString();
    PCREDENTIALW credential = nullptr;
    if (!CredReadW(target.c_str(), CRED_TYPE_GENERIC, 0, &credential))
        return GetLastError() == ERROR_NOT_FOUND ? Status::Missing : Status::Error;
    value = QByteArray(reinterpret_cast<const char*>(credential->CredentialBlob), credential->CredentialBlobSize);
    CredFree(credential);
    return Status::Ok;
#elif defined(Q_OS_MACOS)
    auto request = query(entry);
    CFDictionarySetValue(request, kSecReturnData, kCFBooleanTrue);
    CFTypeRef result = nullptr;
    const auto status = SecItemCopyMatching(request, &result);
    CFRelease(request);
    if (status != errSecSuccess)
        return status == errSecItemNotFound ? Status::Missing : Status::Error;
    const auto data = static_cast<CFDataRef>(result);
    value = QByteArray(reinterpret_cast<const char*>(CFDataGetBytePtr(data)), CFDataGetLength(data));
    CFRelease(result);
    return Status::Ok;
#else
    Q_UNUSED(entry);
    return Status::Error;
#endif
}

Status write(const QString& entry, const QByteArray& value)
{
    if (value.isEmpty() || value.size() > 2560)
        return Status::Error;
#ifdef Q_OS_WIN
    auto target = (QString::fromLatin1(Service) + '/' + entry).toStdWString();
    CREDENTIALW credential{};
    credential.Type = CRED_TYPE_GENERIC;
    credential.TargetName = target.data();
    credential.CredentialBlobSize = static_cast<DWORD>(value.size());
    credential.CredentialBlob = reinterpret_cast<LPBYTE>(const_cast<char*>(value.constData()));
    credential.Persist = CRED_PERSIST_LOCAL_MACHINE;
    return CredWriteW(&credential, 0) ? Status::Ok : Status::Error;
#elif defined(Q_OS_MACOS)
    auto request = query(entry);
    auto data = CFDataCreate(nullptr, reinterpret_cast<const UInt8*>(value.constData()), value.size());
    auto attributes = CFDictionaryCreateMutableCopy(nullptr, 0, request);
    CFDictionarySetValue(attributes, kSecValueData, data);
    auto status = SecItemAdd(attributes, nullptr);
    CFRelease(attributes);
    if (status == errSecDuplicateItem) {
        const void* key = kSecValueData;
        const void* secret = data;
        auto update = CFDictionaryCreate(nullptr, &key, &secret, 1, &kCFTypeDictionaryKeyCallBacks, &kCFTypeDictionaryValueCallBacks);
        status = SecItemUpdate(request, update);
        CFRelease(update);
    }
    CFRelease(request);
    CFRelease(data);
    return status == errSecSuccess ? Status::Ok : Status::Error;
#else
    Q_UNUSED(entry);
    return Status::Error;
#endif
}

QString recoveryEntry(const QString& packId, qint64 generation)
{
    return QStringLiteral("pack-recovery/%1/%2").arg(packId).arg(generation);
}

QByteArray decodeKey(const QString& input)
{
    const auto encoded = input.trimmed().toLatin1();
    if (encoded.size() != 43)
        return {};
    const auto decoded = QByteArray::fromBase64Encoding(encoded, QByteArray::Base64UrlEncoding | QByteArray::AbortOnBase64DecodingErrors);
    return decoded && decoded.decoded.size() == 32 &&
                   decoded.decoded.toBase64(QByteArray::Base64UrlEncoding | QByteArray::OmitTrailingEquals) == encoded
               ? decoded.decoded
               : QByteArray{};
}

bool validRepository(const QString& repository)
{
    static const QRegularExpression pattern(R"(\A[a-z0-9](?:[a-z0-9-]{0,37}[a-z0-9])?/[a-z0-9_.-]{1,100}\z)");
    return pattern.match(repository).hasMatch() && !repository.section('/', 0, 0).contains("--") &&
           !repository.endsWith("/.") && !repository.endsWith("/..");
}

bool validToken(const QString& token)
{
    static const QRegularExpression pattern(R"(\Agithub_pat_[a-zA-Z0-9_]+\z)");
    return token.size() <= 2560 && pattern.match(token).hasMatch();
}
}
