#include <unistd.h>
#include <BluezQt/Adapter>
#include <BluezQt/Device>
#include <BluezQt/InitManagerJob>
#include <BluezQt/Manager>
#include <BluezQt/PendingCall>
#include <BluezQt/MediaPlayer>
#include <BluezQt/MediaPlayerTrack>
#include <QAbstractSlider>
#include <QApplication>
#include <QBluetoothAddress>
#include <QBluetoothDeviceDiscoveryAgent>
#include <QBluetoothDeviceInfo>
#include <QBluetoothLocalDevice>
#include <QBluetoothServiceDiscoveryAgent>
#include <QBluetoothServiceInfo>
#include <QLabel>
#include <QRandomGenerator>
#include <QSharedPointer>
#include <QTimer>
#include <QVBoxLayout>

#include "DashLog.hpp"

#include "app/widgets/progress.hpp"
#include "app/arbiter.hpp"
#include "app/widgets/dialog.hpp"

#include "app/services/bluetooth.hpp"

namespace {

// How long the adapter scans and stays visible to phones after pressing scan.
constexpr int SCAN_SECONDS = 60;
// BlueZ gives up on an agent request after a while; close the dialog before that.
constexpr int PROMPT_TIMEOUT_MS = 30000;

QString device_name(const BluezQt::DevicePtr &device)
{
    return device->name().isEmpty() ? device->address() : device->name();
}

}  // namespace

PairingAgent::PairingAgent(Bluetooth *bluetooth)
    : BluezQt::Agent(bluetooth)
    , bluetooth(bluetooth)
{
}

QDBusObjectPath PairingAgent::objectPath() const
{
    return QDBusObjectPath("/org/dash/bluetooth/agent");
}

BluezQt::Agent::Capability PairingAgent::capability() const
{
    // A screen with accept/cancel buttons: gives numeric comparison on phones.
    return DisplayYesNo;
}

void PairingAgent::requestConfirmation(BluezQt::DevicePtr device, const QString &passkey, const BluezQt::Request<> &request)
{
    DASH_LOG(info) << "[Bluetooth] Confirm pairing with " << device_name(device).toStdString();
    this->bluetooth->show_prompt(
        "Pair with " + device_name(device) + "?",
        "Check that the phone shows this code, then accept on both devices.",
        passkey.rightJustified(6, '0'),
        [device, request](bool accepted) {
            if (accepted) {
                // Trusted devices get their profiles (audio, calls, contacts) without further prompts
                device->setTrusted(true);
                request.accept();
            }
            else {
                request.reject();
            }
        });
}

void PairingAgent::requestAuthorization(BluezQt::DevicePtr device, const BluezQt::Request<> &request)
{
    DASH_LOG(info) << "[Bluetooth] Authorize pairing with " << device_name(device).toStdString();
    this->bluetooth->show_prompt(
        "Pair with " + device_name(device) + "?",
        "Accept to pair this device with the dash.",
        QString(),
        [device, request](bool accepted) {
            if (accepted) {
                device->setTrusted(true);
                request.accept();
            }
            else {
                request.reject();
            }
        });
}

void PairingAgent::authorizeService(BluezQt::DevicePtr device, const QString &uuid, const BluezQt::Request<> &request)
{
    // Paired devices were already accepted by the user: let every profile through
    if (device->isPaired()) {
        DASH_LOG(info) << "[Bluetooth] Authorize service " << uuid.toStdString() << " for " << device_name(device).toStdString();
        device->setTrusted(true);
        request.accept();
        return;
    }

    this->bluetooth->show_prompt(
        "Allow " + device_name(device) + "?",
        "This device wants to connect to the dash.",
        QString(),
        [device, request](bool accepted) {
            if (accepted) {
                device->setTrusted(true);
                request.accept();
            }
            else {
                request.reject();
            }
        });
}

void PairingAgent::requestPinCode(BluezQt::DevicePtr device, const BluezQt::Request<QString> &request)
{
    // Legacy pairing: make up a PIN and have the user type it on the device
    QString pin = QString::number(QRandomGenerator::global()->bounded(1000000)).rightJustified(6, '0');
    this->bluetooth->show_prompt("Pair with " + device_name(device), "Enter this PIN on the device.", pin);
    request.accept(pin);
}

void PairingAgent::displayPinCode(BluezQt::DevicePtr device, const QString &pin_code)
{
    this->bluetooth->show_prompt("Pair with " + device_name(device), "Enter this PIN on the device.", pin_code);
}

void PairingAgent::requestPasskey(BluezQt::DevicePtr device, const BluezQt::Request<quint32> &request)
{
    quint32 passkey = QRandomGenerator::global()->bounded(1000000);
    this->bluetooth->show_prompt("Pair with " + device_name(device), "Enter this code on the device.",
                                 QString::number(passkey).rightJustified(6, '0'));
    request.accept(passkey);
}

void PairingAgent::displayPasskey(BluezQt::DevicePtr device, const QString &passkey, const QString &entered)
{
    // Called again for every key typed on the device; only open the dialog once
    if (entered.isEmpty())
        this->bluetooth->show_prompt("Pair with " + device_name(device), "Enter this code on the device.",
                                     passkey.rightJustified(6, '0'));
}

void PairingAgent::cancel()
{
    DASH_LOG(info) << "[Bluetooth] Pairing request cancelled";
    this->bluetooth->close_prompt();
}

void PairingAgent::release()
{
    DASH_LOG(info) << "[Bluetooth] Pairing agent released";
}

Bluetooth::Bluetooth(Arbiter &arbiter)
    : QObject(qApp)
    , arbiter(arbiter)
{
    DASH_LOG(info) << "[Bluetooth] Init";

    // Setup the scan timeout
    this->scan_timer = new QTimer(this);
    this->scan_timer->setSingleShot(true);
    connect(this->scan_timer, &QTimer::timeout, [this]{ this->stop_scan(); });

    this->manager = new BluezQt::Manager(this);
    this->agent = new PairingAgent(this);
    BluezQt::InitManagerJob *job = this->manager->init();

    // Run the job with start() so we don't block this thread
    job->start();
    connect(job, &BluezQt::InitManagerJob::result, [this]{
        DASH_LOG(info) << "[Bluetooth] Init complete!";

        this->register_agent();
        // BlueZ forgets agents when it restarts
        connect(this->manager, &BluezQt::Manager::operationalChanged, [this](bool operational){
            if (operational)
                this->register_agent();
        });

        this->adapter = this->manager->usableAdapter();
        if (this->has_adapter()) {
            this->adapter->setPairable(true);

            for (auto device : this->get_devices()) {
                if (device->mediaPlayer() != nullptr) {
                    this->media_player_device = device;
                    break;
                }
            }

            connect(this->adapter.data(), &BluezQt::Adapter::deviceAdded, [this](BluezQt::DevicePtr device){
                emit device_added(device);
            });
            connect(this->adapter.data(), &BluezQt::Adapter::deviceChanged, [this](BluezQt::DevicePtr device) {
                emit device_changed(device);
                this->update_media_player(device);
            });
            connect(this->adapter.data(), &BluezQt::Adapter::deviceRemoved, [this](BluezQt::DevicePtr device){
                emit device_removed(device);
            });
        }

        DASH_LOG(info) << "[Bluetooth] Has Adapter: " << this->has_adapter() << ", Has Media Device: " << (this->media_player_device != nullptr);

        emit init();
    });
}

void Bluetooth::register_agent()
{
    BluezQt::PendingCall *call = this->manager->registerAgent(this->agent);
    connect(call, &BluezQt::PendingCall::finished, this, [this](BluezQt::PendingCall *call){
        if (call->error()) {
            DASH_LOG(error) << "[Bluetooth] Could not register pairing agent: " << call->errorText().toStdString();
            return;
        }
        BluezQt::PendingCall *default_call = this->manager->requestDefaultAgent(this->agent);
        connect(default_call, &BluezQt::PendingCall::finished, this, [](BluezQt::PendingCall *call){
            if (call->error())
                DASH_LOG(error) << "[Bluetooth] Could not make pairing agent the default: " << call->errorText().toStdString();
            else
                DASH_LOG(info) << "[Bluetooth] Pairing agent registered";
        });
    });
}

void Bluetooth::show_prompt(const QString &title, const QString &text, const QString &code, std::function<void(bool)> answer)
{
    this->close_prompt();

    Dialog *dialog = new Dialog(this->arbiter, true, this->arbiter.window());
    dialog->setAttribute(Qt::WA_DeleteOnClose);
    dialog->set_title(title);

    QWidget *body = new QWidget(dialog);
    QVBoxLayout *layout = new QVBoxLayout(body);
    QLabel *label = new QLabel(text, body);
    label->setWordWrap(true);
    layout->addWidget(label);
    if (!code.isEmpty()) {
        QLabel *code_label = new QLabel(code, body);
        code_label->setFont(this->arbiter.forge().font(36, true));
        code_label->setAlignment(Qt::AlignCenter);
        layout->addWidget(code_label);
    }
    dialog->set_body(body);

    if (answer) {
        auto answered = QSharedPointer<bool>::create(false);
        QPushButton *accept = new QPushButton("accept");
        // Connected before set_button() adds its close, so this runs first
        connect(accept, &QPushButton::clicked, [answer, answered]{
            if (!*answered) {
                *answered = true;
                answer(true);
            }
        });
        dialog->set_button(accept);
        // Closed by cancel, timeout or a newer request: reject
        connect(dialog, &QObject::destroyed, [answer, answered]{
            if (!*answered) {
                *answered = true;
                answer(false);
            }
        });
    }

    this->prompt = dialog;
    dialog->open(PROMPT_TIMEOUT_MS);
}

void Bluetooth::close_prompt()
{
    if (this->prompt)
        this->prompt->close();
}

void Bluetooth::start_scan()
{
    if (this->has_adapter()) {
        // Visible to phones for as long as we scan, so pairing can start from either side
        this->adapter->setDiscoverableTimeout(SCAN_SECONDS);
        this->adapter->setDiscoverable(true);
        if (!this->adapter->isDiscovering())
            this->adapter->startDiscovery();
        this->scan_timer->start(SCAN_SECONDS * 1000);
        emit scan_status(true);
    }
}

void Bluetooth::stop_scan()
{
    if (this->has_adapter()) {
        this->scan_timer->stop();
        if (this->adapter->isDiscovering())
            this->adapter->stopDiscovery();
        this->adapter->setDiscoverable(false);
        emit scan_status(false);
    }
}

void Bluetooth::toggle_device(BluezQt::DevicePtr device)
{
    // Asynchronous on purpose: pairing calls back into our agent, which needs the event loop
    if (device->isConnected()) {
        device->disconnectFromDevice();
    }
    else if (device->isPaired()) {
        device->connectToDevice();
    }
    else {
        DASH_LOG(info) << "[Bluetooth] Pairing with " << device_name(device).toStdString();
        BluezQt::PendingCall *call = device->pair();
        connect(call, &BluezQt::PendingCall::finished, this, [device](BluezQt::PendingCall *call){
            if (call->error()) {
                DASH_LOG(error) << "[Bluetooth] Pairing with " << device_name(device).toStdString() << " failed: " << call->errorText().toStdString();
                return;
            }
            device->setTrusted(true);
            device->connectToDevice();
        });
    }
}

void Bluetooth::update_media_player(BluezQt::DevicePtr device)
{
    if (device->mediaPlayer() != nullptr) {
        emit media_player_status_changed(device->mediaPlayer()->status());
        emit media_player_track_changed(device->mediaPlayer()->track());
        emit media_player_changed(device->name(), device->mediaPlayer());
        this->media_player_device = device;
        //this->last_connected_device = device;  // Store the last connected device
    }
    else if (this->media_player_device == device) {
        emit media_player_status_changed(BluezQt::MediaPlayer::Status::Paused);
        emit media_player_track_changed(BluezQt::MediaPlayerTrack());
        emit media_player_changed(QString(), QSharedPointer<BluezQt::MediaPlayer>(nullptr));
    }
}