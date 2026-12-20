#include "AAHandler.hpp"

#include <QJsonArray>
#include <QMutexLocker>

#include "aasdk_proto/NavigationGuidanceEnums.pb.h"


AAHandler::AAHandler() :
QObject()
{

}

AAHandler::~AAHandler()
{

}

void AAHandler::injectButtonPressHelper(aasdk::proto::enums::ButtonCode::Enum buttonCode, Action::ActionState actionState)
{
    switch(actionState)
    {
        case(Action::ActionState::Activated):
            this->injectButtonPress(buttonCode, openauto::projection::ButtonEventType::PRESS);
            break;
        case(Action::ActionState::Deactivated):
            this->injectButtonPress(buttonCode, openauto::projection::ButtonEventType::RELEASE);
            break;
        case(Action::ActionState::Triggered):
        default:
            this->injectButtonPress(buttonCode, openauto::projection::ButtonEventType::NONE);
            break;   
    }
}

void AAHandler::mediaPlaybackUpdate(const aasdk::proto::messages::MediaInfoChannelPlaybackData& playback)
{
    emit aa_media_playback_update(playback);
}

void AAHandler::mediaMetadataUpdate(const aasdk::proto::messages::MediaInfoChannelMetadataData& metadata)
{
    emit aa_media_metadata_update(metadata);
}


void AAHandler::navigationStatusUpdate(const aasdk::proto::messages::NavigationStatus& navStatus)
{
    {
        QMutexLocker lock(&nav_mutex_);
        nav_status_ = navStatus;
        if (navStatus.status() == aasdk::proto::messages::NavigationStatus::INACTIVE ||
            navStatus.status() == aasdk::proto::messages::NavigationStatus::UNAVAILABLE) {
            // Route ended: drop the details of the last one.
            nav_notification_.Clear();
            nav_next_turn_.Clear();
        }
    }
    emit aa_navigation_status_update(navStatus);
}
void AAHandler::navigationNotification(const aasdk::proto::messages::NavigationNotification& notification)
{
    {
        QMutexLocker lock(&nav_mutex_);
        nav_notification_ = notification;
    }
    emit aa_navigation_notification(notification);
}

void AAHandler::navigationNextTurnDistance(const aasdk::proto::messages::NavigationNextTurnDistanceEvent& event)
{
    {
        QMutexLocker lock(&nav_mutex_);
        nav_next_turn_ = event;
    }
    emit aa_navigation_next_turn_distance(event);
}

namespace {

namespace msg = aasdk::proto::messages;
namespace enums = aasdk::proto::enums;

// Name of an enum value, or its number if this version does not know it (newer phone).
template <typename IsValid, typename Name>
QJsonValue enum_name(int value, IsValid is_valid, Name name)
{
    if (is_valid(value))
        return QString::fromStdString(name(value));
    return value;
}

QJsonValue maneuver_type(int value)
{
    return enum_name(value, enums::NavigationManeuverKind_Enum_IsValid, [](int v) {
        return enums::NavigationManeuverKind_Enum_Name(static_cast<enums::NavigationManeuverKind_Enum>(v));
    });
}

QJsonValue lane_shape(int value)
{
    return enum_name(value, enums::NavigationLaneShape_Enum_IsValid, [](int v) {
        return enums::NavigationLaneShape_Enum_Name(static_cast<enums::NavigationLaneShape_Enum>(v));
    });
}

QJsonValue distance_unit(int value)
{
    return enum_name(value, enums::NavigationDistanceDisplayUnit_Enum_IsValid, [](int v) {
        return enums::NavigationDistanceDisplayUnit_Enum_Name(static_cast<enums::NavigationDistanceDisplayUnit_Enum>(v));
    });
}

QString text(const std::string &value) { return QString::fromStdString(value); }

QJsonObject turn_distance(const msg::NavigationTurnDistance &distance)
{
    QJsonObject obj;
    if (distance.has_distance_value())
        obj["distanceValue"] = distance.distance_value();  // meters
    if (distance.has_display_text())
        obj["displayText"] = text(distance.display_text());
    if (distance.has_distance_unit())
        obj["distanceUnit"] = distance_unit(distance.distance_unit());
    return obj;
}

QJsonObject step(const msg::NavigationStep &step)
{
    QJsonObject obj;
    if (step.has_maneuver()) {
        QJsonObject maneuver;
        if (step.maneuver().has_type())
            maneuver["type"] = maneuver_type(step.maneuver().type());
        if (step.maneuver().has_roundabout_exit_number())
            maneuver["roundaboutExitNumber"] = step.maneuver().roundabout_exit_number();
        if (step.maneuver().has_roundabout_turn_angle())
            maneuver["roundaboutTurnAngle"] = step.maneuver().roundabout_turn_angle();
        obj["maneuver"] = maneuver;
    }
    if (step.has_instruction())
        obj["instruction"] = text(step.instruction().text());
    QJsonArray lanes;
    for (const auto &lane : step.lanes()) {
        QJsonArray directions;
        for (const auto &direction : lane.directions()) {
            QJsonObject entry;
            entry["shape"] = lane_shape(direction.shape());
            entry["isRecommended"] = direction.is_recommended();
            directions.append(entry);
        }
        lanes.append(QJsonObject{{"directions", directions}});
    }
    obj["lanes"] = lanes;
    QJsonArray road_names;
    for (const auto &name : step.road_info().road_names())
        road_names.append(text(name));
    obj["roadNames"] = road_names;
    return obj;
}

}  // namespace

QJsonObject AAHandler::get_nav_state() const
{
    QMutexLocker lock(&nav_mutex_);
    QJsonObject obj;

    // NavigationState
    if (nav_status_.has_status())
        obj["navStatus"] = enum_name(nav_status_.status(), msg::NavigationStatus_Enum_IsValid, [](int v) {
            return msg::NavigationStatus_Enum_Name(static_cast<msg::NavigationStatus_Enum>(v));
        });

    // NavigationNotification (0x8006)
    QJsonArray steps;
    for (const auto &entry : nav_notification_.steps())
        steps.append(step(entry));
    obj["steps"] = steps;
    QJsonArray destinations;
    for (const auto &destination : nav_notification_.destinations()) {
        QJsonObject entry;
        entry["address"] = text(destination.address());
        if (destination.has_charging_station()) {
            const auto &station = destination.charging_station();
            entry["chargingStation"] = QJsonObject{{"connectorCount", station.connector_count()},
                                                   {"availableCount", station.available_count()},
                                                   {"maxPowerKw", station.max_power_kw()}};
        }
        destinations.append(entry);
    }
    obj["destinations"] = destinations;

    // NavigationNextTurnDistanceEvent (0x8007)
    if (nav_next_turn_.has_step_distance()) {
        QJsonObject step_distance;
        step_distance["distance"] = turn_distance(nav_next_turn_.step_distance().distance());
        step_distance["timeToStepSeconds"] = static_cast<double>(nav_next_turn_.step_distance().time_to_step_seconds());
        obj["stepDistance"] = step_distance;
    }
    QJsonArray destination_distances;
    for (const auto &destination : nav_next_turn_.destination_distances()) {
        QJsonObject entry;
        entry["distance"] = turn_distance(destination.distance());
        entry["estimatedTimeOfArrival"] = text(destination.estimated_time_of_arrival());
        entry["timeToArrivalSeconds"] = static_cast<double>(destination.time_to_arrival_seconds());
        destination_distances.append(entry);
    }
    obj["destinationDistances"] = destination_distances;
    if (nav_next_turn_.has_current_road())
        obj["currentRoad"] = text(nav_next_turn_.current_road().text());

    return obj;
}
