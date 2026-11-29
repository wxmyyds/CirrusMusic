#include "../support/presentation_playback_snapshot.h"
#include "app.h"

#include <QQmlComponent>
#include <QQmlEngine>
#include <QtQml/QQmlExtensionPlugin>
#include <QtTest>

Q_IMPORT_QML_PLUGIN(Cirrus_ThemePlugin)
Q_IMPORT_QML_PLUGIN(Cirrus_ControlsPlugin)
Q_IMPORT_QML_PLUGIN(Cirrus_PresentationPlugin)
Q_IMPORT_QML_PLUGIN(Cirrus_ComponentsPlugin)
Q_IMPORT_QML_PLUGIN(M3ShapesPlugin)

class SongSwapTest final : public QObject
{
    Q_OBJECT
  private slots:
    void badgeFollowsTheShownCover()
    {
        namespace ui = cirrus::ui;
        ui::Sources sources;
        auto playback = std::make_unique<cirrus::test::UiPlaybackSnapshot>();
        auto* input = playback.get();
        sources.playback = std::move(playback);
        const auto publish = [input](const QString& key, ui::playback::Provider provider) {
            ui::PlaybackSnapshot next;
            next.current.key = key;
            next.current.title = key;
            next.current.coverKey = key;
            next.provider = provider;
            input->publish(std::move(next));
        };
        publish("1", ui::playback::Bilibili);
        ui::App::install(std::move(sources));

        QQmlEngine engine;
        QQmlComponent component(&engine);
        component.setData(R"(
            import Cirrus.Components
            SongSwap { readonly property string shownCover: song ? song.coverKey : "" }
        )", QUrl());
        QVERIFY2(component.isReady(), qPrintable(component.errorString()));
        std::unique_ptr<QObject> swap(component.create());
        QVERIFY2(swap, qPrintable(component.errorString()));
        const auto cover = [&] { return swap->property("shownCover").toString(); };
        const auto badge = [&] { return swap->property("provider").toInt(); };
        QCOMPARE(cover(), QString("1"));
        QCOMPARE(badge(), int(ui::playback::Bilibili));

        publish("2", ui::playback::Netease);
        // No event loop turn: the old cover and badge are both still sliding out.
        QCOMPARE(cover(), QString("1"));
        QCOMPARE(badge(), int(ui::playback::Bilibili));
        QTRY_COMPARE(cover(), QString("2"));
        QCOMPARE(badge(), int(ui::playback::Netease));

        // Source resolution after the new cover appears must update its badge in place.
        publish("2", ui::playback::Bilibili);
        QCOMPARE(cover(), QString("2"));
        QCOMPARE(badge(), int(ui::playback::Bilibili));
    }
};

QTEST_MAIN(SongSwapTest)
#include "song_swap_test.moc"
