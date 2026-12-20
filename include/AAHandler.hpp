#pragma once

#include <QJsonObject>
#include <QString>
#include <QByteArray>
#include <QMutex>

#include "openauto/Service/IAndroidAutoInterface.hpp"
#include "app/action.hpp"

class AAHandler : public QObject, public openauto::service::IAndroidAutoInterface {
    Q_OBJECT

   public:
    AAHandler();
    ~AAHandler();
    void mediaPlaybackUpdate(const aasdk::proto::messages::MediaInfoChannelPlaybackData& playback) override;
    void mediaMetadataUpdate(const aasdk::proto::messages::MediaInfoChannelMetadataData& metadata) override;
    void navigationStatusUpdate(const aasdk::proto::messages::NavigationStatus& navStatus) override;
    void navigationNotification(const aasdk::proto::messages::NavigationNotification& notification) override;
    void navigationNextTurnDistance(const aasdk::proto::messages::NavigationNextTurnDistanceEvent& event) override;
    void injectButtonPressHelper(aasdk::proto::enums::ButtonCode::Enum buttonCode, Action::ActionState actionState);

    // Navigation state for the server ("androidauto/nav"). Mirrors the AA guidance messages
    // (0x8006 / 0x8007) with their field names in camelCase; enum values as their names.
    QJsonObject get_nav_state() const;

   private:
    // Written from openauto's thread, read by the server in the GUI thread.
    mutable QMutex nav_mutex_;
    aasdk::proto::messages::NavigationStatus nav_status_;
    aasdk::proto::messages::NavigationNotification nav_notification_;
    aasdk::proto::messages::NavigationNextTurnDistanceEvent nav_next_turn_;

   signals:
    void aa_media_metadata_update(const aasdk::proto::messages::MediaInfoChannelMetadataData& metadata);
    void aa_media_playback_update(const aasdk::proto::messages::MediaInfoChannelPlaybackData& playback);
    void aa_navigation_status_update(const aasdk::proto::messages::NavigationStatus& navStatus);
    void aa_navigation_notification(const aasdk::proto::messages::NavigationNotification& notification);
    void aa_navigation_next_turn_distance(const aasdk::proto::messages::NavigationNextTurnDistanceEvent& event);
};
