#pragma once
#include <QMetaType>
#include <QString>

namespace cirrus::domain
{
enum class BiliAccountStatus {
    LoggedOut, LoggedIn, Checking, InvalidCookie, NetworkError, StorageError, CredentialRejected
};
struct BiliAccountState {
    BiliAccountStatus status = BiliAccountStatus::LoggedOut;
    QString name;
    bool signedIn = false; // independent of the latest operation (e.g. a failed replacement)
    friend bool operator==(const BiliAccountState&, const BiliAccountState&) = default;
};
} // namespace cirrus::domain
Q_DECLARE_METATYPE(cirrus::domain::BiliAccountState)
