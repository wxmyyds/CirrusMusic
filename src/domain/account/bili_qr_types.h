#pragma once

#include <QMetaType>
#include <QUrl>

namespace cirrus::domain
{
enum class BiliQrPhase { Idle, Loading, WaitingForScan, WaitingForConfirmation,
                         Confirming, Expired, Failed, SignedIn };
enum class BiliQrError { None, Network, Protocol, RiskControl, Rejected, Storage, Busy };

// Ephemeral login challenge: never persist or log the URL or its query.
struct BiliQrState {
    quint64 attempt = 0;
    BiliQrPhase phase = BiliQrPhase::Idle;
    QUrl loginUrl;
    BiliQrError error = BiliQrError::None;
};
} // namespace cirrus::domain
Q_DECLARE_METATYPE(cirrus::domain::BiliQrState)
