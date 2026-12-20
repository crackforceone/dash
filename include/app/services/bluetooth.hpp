#pragma once

#include <functional>

#include <BluezQt/Adapter>
#include <BluezQt/Agent>
#include <BluezQt/Device>
#include <BluezQt/Manager>
#include <BluezQt/MediaPlayer>
#include <BluezQt/MediaPlayerTrack>
#include <QList>
#include <QMainWindow>
#include <QMap>
#include <QObject>
#include <QPair>
#include <QPointer>
#include <QPushButton>
#include <QString>

#include "app/widgets/progress.hpp"

class Arbiter;
class Bluetooth;
class Dialog;

// Answers BlueZ's pairing requests by asking the user on the dash, so a phone
// can pair without anyone typing "yes" into bluetoothctl.
class PairingAgent : public BluezQt::Agent {
   public:
    PairingAgent(Bluetooth *bluetooth);

    QDBusObjectPath objectPath() const override;
    Capability capability() const override;

    void requestPinCode(BluezQt::DevicePtr device, const BluezQt::Request<QString> &request) override;
    void displayPinCode(BluezQt::DevicePtr device, const QString &pin_code) override;
    void requestPasskey(BluezQt::DevicePtr device, const BluezQt::Request<quint32> &request) override;
    void displayPasskey(BluezQt::DevicePtr device, const QString &passkey, const QString &entered) override;
    void requestConfirmation(BluezQt::DevicePtr device, const QString &passkey, const BluezQt::Request<> &request) override;
    void requestAuthorization(BluezQt::DevicePtr device, const BluezQt::Request<> &request) override;
    void authorizeService(BluezQt::DevicePtr device, const QString &uuid, const BluezQt::Request<> &request) override;
    void cancel() override;
    void release() override;

   private:
    Bluetooth *bluetooth;
};

class Bluetooth : public QObject {
    Q_OBJECT

   public:
    Bluetooth(Arbiter &arbiter);

    void start_scan();
    void stop_scan();
    void toggle_device(BluezQt::DevicePtr device);

    // Show a pairing dialog. With an answer callback it gets an accept button,
    // and the callback runs exactly once: true on accept, false on cancel or timeout.
    void show_prompt(const QString &title, const QString &text, const QString &code = QString(),
                     std::function<void(bool)> answer = nullptr);
    void close_prompt();
    inline QList<BluezQt::DevicePtr> get_devices()
    {
        return this->has_adapter() ? this->adapter->devices() : QList<BluezQt::DevicePtr>();
    }
    inline QPair<QString, BluezQt::MediaPlayerPtr> get_media_player()
    {
        if (this->media_player_device != nullptr)
            return {this->media_player_device->name(), this->media_player_device->mediaPlayer()};

        return {QString(), QSharedPointer<BluezQt::MediaPlayer>(nullptr)};
    }
    inline bool has_adapter() { return this->adapter != nullptr; }

   private:
    void update_media_player(BluezQt::DevicePtr device);
    void register_agent();

    Arbiter &arbiter;
    BluezQt::Manager *manager;
    PairingAgent *agent;
    QPointer<Dialog> prompt;
    BluezQt::AdapterPtr adapter;
    BluezQt::DevicePtr media_player_device;
    QTimer *scan_timer;

   signals:
    void init();
    void device_added(BluezQt::DevicePtr);
    void device_changed(BluezQt::DevicePtr);
    void device_removed(BluezQt::DevicePtr);
    void media_player_changed(QString, BluezQt::MediaPlayerPtr);
    void media_player_status_changed(BluezQt::MediaPlayer::Status);
    void media_player_track_changed(BluezQt::MediaPlayerTrack);
    void scan_status(bool);
};

