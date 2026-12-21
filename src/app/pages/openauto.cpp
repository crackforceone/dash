#include "app/pages/openauto.hpp"

#include <QNetworkInterface>
#include <QAbstractSocket>
#include <QBluetoothLocalDevice>
#include <QFile>
#include <QProcess>

#include <chrono>
#include <future>
#include <memory>

#include "openauto/ResumeTiming.hpp"

namespace
{
constexpr int kResumeTickMs = 200;
constexpr qint64 kResumeGiveUpMs = 90000;
// Audio: dash_mic / dash_out are rebuilt by ~/.config/pulse/dash-audio.sh after the USB audio
// devices come back. Before kAudioMinMs a stale dash_out from before the suspend can still exist,
// so presence only counts from then on. kAudioCapMs bounds the wait (a missing mic must never
// keep Android Auto from coming back).
constexpr qint64 kAudioMinMs = 1500;
constexpr qint64 kAudioCapMs = 6000;
constexpr qint64 kAudioCheckEveryMs = 400;
// One PulseAudio query may take this long. A frozen PulseAudio (seen once when the USB audio devices
// lost power mid-stream) never answers; without a limit the query would hang and hold the gate shut.
constexpr qint64 kAudioQueryTimeoutMs = 1500;
constexpr qint64 kBluetoothRetryAfterMs = 8000;
constexpr int kBluetoothMaxAttempts = 3;
constexpr qint64 kHotspotRetryAfterMs = 10000;
constexpr int kHotspotMaxKicks = 2;

// Starts the hotspot connection on wlan0 if NetworkManager has the device but has not started
// anything yet. NetworkManager's own autoconnect waits 6-9 s here (measured), most likely for
// its first Wi-Fi scan, which an access point does not need.
// Exit codes: 0 started, 70 wlan0 not ready yet, 71 NetworkManager already activating, 72 no such
// connection, anything else = nmcli's own exit code (e.g. 4 "activation failed", which is what a
// polkit "Not authorized" gives). The script's own codes are kept clear of nmcli's (0-10).
const char *kHotspotScript = R"SH(
st=$(nmcli -t -g GENERAL.STATE device show wlan0 2>/dev/null)
case "$st" in
  30*) ;;
  ""|0*|10*|20*) echo "wlan0 state: ${st:-not known to NetworkManager yet}"; exit 70 ;;
  *) echo "wlan0 state: $st"; exit 71 ;;
esac
nmcli -t -g connection.id connection show id "$1" >/dev/null 2>&1 || { echo "no NetworkManager connection named '$1'"; exit 72; }
# Start the hotspot in the background, then abort NetworkManager's Wi-Fi scan: wpa_supplicant
# only starts the access point after the scan, which takes ~6 s on this dongle (41 channels,
# 16 of them passive radar channels). Needs /etc/sudoers.d/dash-wifi-scan; without it this
# just fails and the hotspot comes up after the scan as before.
nmcli --wait 20 connection up id "$1" ifname wlan0 2>&1 &
up=$!
for delay in 0.3 0.7; do
  sleep "$delay"
  echo "scan-abort: $(sudo -n /usr/sbin/iw dev wlan0 scan abort 2>&1 || true)"
done
wait "$up"
)SH";
}

#include "app/config.hpp"
#include "app/widgets/progress.hpp"
#include "app/widgets/snes.hpp"
#include "app/window.hpp"
#include "DashLog.hpp"

OpenAutoWorker::OpenAutoWorker(std::function<void(bool)> callback, bool night_mode, QWidget *frame, Arbiter &arbiter)
    : QObject(qApp),
      io_service(),
      work(io_service),
      configuration(Config::get_instance()->openauto_config),
      tcp_wrapper(),
      usb_wrapper((libusb_init(&usb_context), usb_context)),
      query_factory(usb_wrapper, io_service),
      query_chain_factory(usb_wrapper, io_service, query_factory),
      service_factory(io_service, configuration, frame, callback, night_mode),
      android_auto_entity_factory(io_service, configuration, service_factory),
      usb_hub(std::make_shared<aasdk::usb::USBHub>(usb_wrapper, io_service, query_chain_factory)),
      connected_accessories_enumerator(
          std::make_shared<aasdk::usb::ConnectedAccessoriesEnumerator>(usb_wrapper, io_service, query_chain_factory)),
      app(std::make_shared<openauto::App>(io_service, usb_wrapper, tcp_wrapper, android_auto_entity_factory, usb_hub,
                                          connected_accessories_enumerator))
{
    this->create_usb_workers();
    this->create_io_service_workers();

    this->app->waitForDevice(true);
    AAHandler *aa_handler = arbiter.android_auto().handler;
    service_factory.setAndroidAutoInterface(aa_handler);
    aa_handler->setServiceFactory(&service_factory);

    this->resume_timer_ = new QTimer(this);
    this->resume_timer_->setInterval(kResumeTickMs);
    connect(this->resume_timer_, &QTimer::timeout, this, [this]() { this->resumeTick(); });

    // After a resume, hold the phone back until the audio chain is rebuilt (bounded, see resumeTickAudio).
    openauto::resume::setSocketInfoGate([this]() { return this->audio_gate_open_.load(); });

    connect(&arbiter, &Arbiter::systemSuspending, this, &OpenAutoWorker::handleSuspendResume);
}


void OpenAutoWorker::restart_session()
{
    DASH_LOG(info) << "[OpenAutoWorker] Restarting Android Auto for the new projection size.";
    this->app->restartSession();
    // The phone does not come back by itself: ask it over the still open Bluetooth (RFCOMM) link,
    // once the old session is gone and the listener waits again.
    // The phone confirms the shutdown within ~30 ms and the listening socket stays open.
    QTimer::singleShot(200, this, [this]() { this->service_factory.requestWirelessReconnect(); });
}

OpenAutoWorker::~OpenAutoWorker()
{
    // Nothing stopped the worker threads before: io_service.run() never returns while `work`
    // exists, and the USB thread loops until the io_service is stopped. The joins below then
    // blocked forever, so on exit dash hung here with the Android Auto session (and its audio)
    // still running, and systemd never saw it end and never restarted it.
    DASH_LOG(info) << "[OpenAutoWorker] Shutting down Android Auto.";
    if (this->app != nullptr)
        this->app->stop();
    // App::stop() runs on the io_service (its strand): give it a moment to end the session
    // before the io_service stops. Shared, because the handler can run after the wait timed out.
    auto drained = std::make_shared<std::promise<void>>();
    std::future<void> drained_future = drained->get_future();
    this->io_service.post([drained] { drained->set_value(); });
    drained_future.wait_for(std::chrono::milliseconds(500));

    this->io_service.stop();
    // The USB thread waits in libusb_handle_events_timeout_completed() for up to 180 s: wake it,
    // it then sees the stopped io_service and returns.
    libusb_interrupt_event_handler(this->usb_context);
    for (auto &thread : this->thread_pool) {
        if (thread.joinable())
            thread.join();
    }
    libusb_exit(this->usb_context);
    DASH_LOG(info) << "[OpenAutoWorker] Android Auto stopped.";
}

void OpenAutoWorker::create_usb_workers()
{
    std::function<void()> worker = [this]() {
        timeval event_timeout = {180, 0};
        while (!this->io_service.stopped())
            libusb_handle_events_timeout_completed(this->usb_context, &event_timeout, nullptr);
    };

    this->thread_pool.emplace_back(worker);
    this->thread_pool.emplace_back(worker);
    this->thread_pool.emplace_back(worker);
    this->thread_pool.emplace_back(worker);
}

void OpenAutoWorker::create_io_service_workers()
{
    std::function<void()> worker = [this]() { this->io_service.run(); };

    this->thread_pool.emplace_back(worker);
    this->thread_pool.emplace_back(worker);
    this->thread_pool.emplace_back(worker);
    this->thread_pool.emplace_back(worker);
}

void OpenAutoWorker::handleSuspendResume(bool before)
{
    if(before)
    {
        DASH_LOG(info) << "[OpenAutoWorker] System suspending: closing wireless listener.";
        this->stopResumeSequence("system suspending");
        this->app->prepareForSuspend();
        return;
    }

    DASH_LOG(info) << "[OpenAutoWorker] System resumed: starting reconnect sequence.";
    openauto::resume::begin();
    openauto::resume::mark(openauto::resume::kSignal);

    resume_running_ = true;
    wlan0_seen_ = false;
    hotspot_up_ = false;
    hotspot_kick_done_ = false;
    hotspot_kicks_ = 0;
    hotspot_last_kick_ = -kHotspotRetryAfterMs;
    bt_adapter_ready_ = false;
    bt_attempts_ = 0;
    bt_last_attempt_ = 0;
    audio_last_check_ = -kAudioCheckEveryMs;
    phone_on_hotspot_ = false;
    audio_gate_open_ = false;

    const QByteArray connection = qgetenv("DASH_HOTSPOT_CONNECTION");
    hotspot_connection_ = connection.isEmpty() ? QString::fromStdString(this->configuration->getWifiSSID())
                                               : QString::fromLocal8Bit(connection);

    // The listener binds 0.0.0.0:5000, it needs neither wlan0 nor audio.
    this->app->restartWirelessAfterResume();

    this->resumeTick();
    resume_timer_->start();
}

void OpenAutoWorker::stopResumeSequence(const std::string &reason)
{
    if(resume_timer_->isActive())
    {
        resume_timer_->stop();
    }
    if(hotspot_process_ != nullptr)
    {
        hotspot_process_->kill();
    }
    if(audio_process_ != nullptr)
    {
        audio_process_->kill();
    }
    resume_running_ = false;
    audio_gate_open_ = true;
    openauto::resume::finish(reason);
}

void OpenAutoWorker::resumeTick()
{
    if(!resume_running_)
    {
        return;
    }

    if(!openauto::resume::active())
    {
        // Ended by the first video frame (summary already logged).
        this->stopResumeSequence("done");
        return;
    }

    const qint64 elapsed = openauto::resume::elapsedMs();
    if(elapsed > kResumeGiveUpMs)
    {
        DASH_LOG(warning) << "[OpenAutoWorker] Android Auto not back " << kResumeGiveUpMs / 1000
                          << " s after resume; stopping the resume sequence (normal reconnect logic continues).";
        this->stopResumeSequence("gave up after 90 s");
        return;
    }

    this->resumeTickBluetooth(elapsed);
    this->resumeTickHotspot(elapsed);
    this->resumeTickAudio(elapsed);
    this->resumeTickPhoneOnHotspot();
}

void OpenAutoWorker::resumeTickBluetooth(qint64 elapsed)
{
    namespace resume = openauto::resume;

    if(resume::reached(resume::kPhoneBluetooth))
    {
        return;
    }

    if(!bt_adapter_ready_)
    {
        const auto adapters = QBluetoothLocalDevice::allDevices();
        if(adapters.isEmpty())
        {
            return;
        }
        QBluetoothLocalDevice adapter(adapters.first().address());
        if(!adapter.isValid() || adapter.hostMode() == QBluetoothLocalDevice::HostPoweredOff)
        {
            return;
        }
        bt_adapter_ready_ = true;
        resume::mark("Bluetooth adapter ready");
    }

    // The phone gets the hotspot details only once wlan0 has its IP (AndroidBluetoothServer
    // holds them back), so reconnecting Bluetooth in parallel with the hotspot start is safe.
    if(bt_attempts_ == 0 || (bt_attempts_ < kBluetoothMaxAttempts && elapsed - bt_last_attempt_ >= kBluetoothRetryAfterMs))
    {
        ++bt_attempts_;
        bt_last_attempt_ = elapsed;
        resume::mark(bt_attempts_ == 1 ? std::string("Bluetooth reconnect started")
                                       : "Bluetooth reconnect retry " + std::to_string(bt_attempts_ - 1));
        this->service_factory.autoconnectBluetooth();
    }
}

void OpenAutoWorker::resumeTickHotspot(qint64 elapsed)
{
    namespace resume = openauto::resume;

    if(hotspot_up_)
    {
        return;
    }

    if(!wlan0_seen_)
    {
        if(!QNetworkInterface::interfaceFromName("wlan0").isValid())
        {
            return;
        }
        wlan0_seen_ = true;
        resume::mark("wlan0 present");
    }

    if(!this->wlan0IPv4().isEmpty())
    {
        hotspot_up_ = true;
        resume::mark("hotspot up (wlan0 has its IP)");
        return;
    }

    if(hotspot_kick_done_ || hotspot_process_ != nullptr || hotspot_connection_.isEmpty())
    {
        return;
    }
    // After a successful "connection up", only try again if wlan0 still has no IP 10 s later.
    if(hotspot_kicks_ >= kHotspotMaxKicks ||
       (hotspot_kicks_ > 0 && elapsed - hotspot_last_kick_ < kHotspotRetryAfterMs))
    {
        return;
    }

    hotspot_process_ = new QProcess(this);
    QProcess *process = hotspot_process_;
    connect(process, QOverload<int, QProcess::ExitStatus>::of(&QProcess::finished), this,
            [this, process, elapsed](int exitCode, QProcess::ExitStatus status) {
                namespace resume = openauto::resume;
                const QString output = QString::fromLocal8Bit(process->readAll()).trimmed();
                hotspot_process_ = nullptr;
                process->deleteLater();
                if(!resume_running_ || status != QProcess::NormalExit)
                {
                    return;
                }
                switch(exitCode)
                {
                    case 0:
                        ++hotspot_kicks_;
                        hotspot_last_kick_ = elapsed;
                        resume::mark("hotspot started by dash (nmcli connection up)");
                        for(const auto &line : output.split('\n'))
                        {
                            if(line.startsWith("scan-abort:"))
                            {
                                DASH_LOG(info) << "[OpenAutoWorker] " << line.trimmed().toStdString();
                            }
                        }
                        break;
                    case 70:
                        // NetworkManager has not taken over wlan0 yet: the next tick asks again.
                        break;
                    case 71:
                        hotspot_kick_done_ = true;
                        resume::mark("NetworkManager started the hotspot on its own");
                        break;
                    default:
                        hotspot_kick_done_ = true;
                        DASH_LOG(warning) << "[OpenAutoWorker] Could not start the hotspot '"
                                          << hotspot_connection_.toStdString() << "' (exit " << exitCode << "): "
                                          << output.toStdString()
                                          << ". Relying on NetworkManager autoconnect (slower)."
                                          << (output.contains("authoriz", Qt::CaseInsensitive)
                                                  ? " dash needs the polkit rule that allows it to control NetworkManager."
                                                  : "");
                        break;
                }
            });
    process->setProcessChannelMode(QProcess::MergedChannels);
    process->start("sh", {"-c", kHotspotScript, "dash-hotspot", hotspot_connection_});
}

void OpenAutoWorker::resumeTickAudio(qint64 elapsed)
{
    namespace resume = openauto::resume;

    if(audio_gate_open_)
    {
        return;
    }

    // The cap applies even while a query is still running: a hanging pactl must not hold the phone back.
    if(elapsed >= kAudioCapMs)
    {
        // A query still running is left to `timeout`, which ends it within kAudioQueryTimeoutMs.
        audio_gate_open_ = true;
        resume::mark("audio chain not ready after 6 s, continuing without it");
        DASH_LOG(warning) << "[OpenAutoWorker] dash_out/dash_mic not in PulseAudio "
                          << kAudioCapMs / 1000 << " s after resume. Starting Android Auto anyway.";
        return;
    }

    if(audio_process_ != nullptr)
    {
        // audio_last_check_ is when the running query started. `timeout` normally ends a hanging query;
        // this kill is only the fallback if `timeout` itself does not return.
        if(elapsed - audio_last_check_ >= 2 * kAudioQueryTimeoutMs)
        {
            audio_process_->kill();
        }
        return;
    }

    if(elapsed < kAudioMinMs || elapsed - audio_last_check_ < kAudioCheckEveryMs)
    {
        return;
    }
    audio_last_check_ = elapsed;

    audio_process_ = new QProcess(this);
    QProcess *process = audio_process_;
    connect(process, QOverload<int, QProcess::ExitStatus>::of(&QProcess::finished), this,
            [this, process](int, QProcess::ExitStatus) {
                const QString output = QString::fromLocal8Bit(process->readAllStandardOutput());
                const bool timedOut = process->exitStatus() == QProcess::CrashExit || process->exitCode() == 137;
                audio_process_ = nullptr;
                process->deleteLater();
                if(!resume_running_ || audio_gate_open_)
                {
                    return;
                }
                if(timedOut)
                {
                    DASH_LOG(warning) << "[OpenAutoWorker] PulseAudio did not answer within "
                                      << kAudioQueryTimeoutMs << " ms (frozen?); asking again.";
                    return;
                }
                if(output.contains("\tdash_out\t") && output.contains("\tdash_mic\t"))
                {
                    audio_gate_open_ = true;
                    openauto::resume::mark("audio chain ready (dash_out + dash_mic)");
                }
            });
    // GNU timeout kills the whole process group (sh and a hanging pactl), which QProcess::kill alone
    // would not: it only kills sh and would leave pactl behind.
    process->start("timeout", {"-s", "KILL", QString::number(kAudioQueryTimeoutMs / 1000.0, 'f', 1), "sh", "-c",
                               "pactl list short sinks; pactl list short sources"});
}

void OpenAutoWorker::resumeTickPhoneOnHotspot()
{
    if(phone_on_hotspot_ || !hotspot_up_)
    {
        return;
    }

    // A complete ARP entry on wlan0 means the phone has joined and has an IP from dnsmasq.
    QFile arp("/proc/net/arp");
    if(!arp.open(QIODevice::ReadOnly | QIODevice::Text))
    {
        return;
    }
    const auto lines = QString::fromLatin1(arp.readAll()).split('\n', QString::SkipEmptyParts);
    for(int i = 1; i < lines.size(); ++i)
    {
        const auto fields = lines[i].simplified().split(' ');
        if(fields.size() >= 6 && fields[5] == "wlan0" && fields[2] == "0x2")
        {
            phone_on_hotspot_ = true;
            openauto::resume::mark("phone joined the hotspot (has an IP)");
            return;
        }
    }
}

QString OpenAutoWorker::wlan0IPv4() const
{
    QNetworkInterface iface = QNetworkInterface::interfaceFromName("wlan0");
    if(!iface.isValid())
    {
        return QString();
    }

    auto flags = iface.flags();
    if(!(flags & QNetworkInterface::IsUp) || !(flags & QNetworkInterface::IsRunning))
    {
        return QString();
    }

    for(const auto& entry : iface.addressEntries())
    {
        if(entry.ip().protocol() == QAbstractSocket::IPv4Protocol && !entry.ip().isLoopback())
        {
            return entry.ip().toString();
        }
    }

    return QString();
}

OpenAutoFrame::OpenAutoFrame(QWidget *parent) : QWidget(parent)
{
    this->setAttribute(Qt::WA_AcceptTouchEvents);
}

void OpenAutoFrame::resizeEvent(QResizeEvent *event)
{
    QWidget::resizeEvent(event);
    emit resized();
}

OpenAutoPage::Settings::Settings(Arbiter &arbiter, QWidget *parent)
    : QWidget(parent)
    , arbiter(arbiter)
{
    this->config = Config::get_instance();

    QVBoxLayout *layout = new QVBoxLayout(this);
    layout->addLayout(this->settings_widget());
}

QSize OpenAutoPage::Settings::sizeHint() const
{
    int label_width = QFontMetrics(this->font()).averageCharWidth() * 20;
    return QSize(label_width * 2, this->height());
}

QLayout *OpenAutoPage::Settings::settings_widget()
{
    QVBoxLayout *layout = new QVBoxLayout();

    layout->addLayout(this->rhd_row_widget(), 1);
    layout->addWidget(Session::Forge::br(), 1);
    layout->addLayout(this->frame_rate_row_widget(), 1);
    layout->addLayout(this->resolution_row_widget(), 1);
    layout->addLayout(this->dpi_row_widget(), 1);
    layout->addWidget(Session::Forge::br(), 1);
    layout->addLayout(this->rt_audio_row_widget(), 1);
    layout->addLayout(this->audio_channels_row_widget(), 1);
    layout->addWidget(Session::Forge::br(), 1);
    layout->addLayout(this->bluetooth_row_widget(), 1);
    layout->addLayout(this->autoconnect_row_widget(), 1);
    layout->addWidget(Session::Forge::br(), 1);
    layout->addLayout(this->connected_indicator_widget(), 1);
    layout->addWidget(Session::Forge::br(), 1);
    layout->addLayout(this->touchscreen_row_widget(), 1);
    // layout->addLayout(this->buttons_row_widget(), 1);

    return layout;
}

QLayout *OpenAutoPage::Settings::rhd_row_widget()
{
    QHBoxLayout *layout = new QHBoxLayout();

    QLabel *label = new QLabel("Right-Hand-Drive");
    layout->addWidget(label, 1);

    Switch *toggle = new Switch();
    toggle->scale(this->arbiter.layout().scale);
    toggle->setChecked(this->config->openauto_config->getHandednessOfTrafficType() ==
                       openauto::configuration::HandednessOfTrafficType::RIGHT_HAND_DRIVE);
    connect(toggle, &Switch::stateChanged, [config = this->config](bool state) {
        config->openauto_config->setHandednessOfTrafficType(
            state ? openauto::configuration::HandednessOfTrafficType::RIGHT_HAND_DRIVE
                  : openauto::configuration::HandednessOfTrafficType::LEFT_HAND_DRIVE);
    });
    layout->addWidget(toggle, 1, Qt::AlignHCenter);

    return layout;
}

QLayout *OpenAutoPage::Settings::frame_rate_row_widget()
{
    QHBoxLayout *layout = new QHBoxLayout();

    QLabel *label = new QLabel("Frame Rate");
    layout->addWidget(label, 1);

    QGroupBox *group = new QGroupBox();
    QVBoxLayout *group_layout = new QVBoxLayout(group);

    QRadioButton *fps_30_button = new QRadioButton("30fps", group);
    fps_30_button->setChecked(this->config->openauto_config->getVideoFPS() == aasdk::proto::enums::VideoFPS::_30);
    connect(fps_30_button, &QRadioButton::clicked,
            [config = this->config]() { config->openauto_config->setVideoFPS(aasdk::proto::enums::VideoFPS::_30); });
    group_layout->addWidget(fps_30_button);

    QRadioButton *fps_60_button = new QRadioButton("60fps", group);
    fps_60_button->setChecked(this->config->openauto_config->getVideoFPS() == aasdk::proto::enums::VideoFPS::_60);
    connect(fps_60_button, &QRadioButton::clicked,
            [config = this->config]() { config->openauto_config->setVideoFPS(aasdk::proto::enums::VideoFPS::_60); });
    group_layout->addWidget(fps_60_button);

    layout->addWidget(group, 1, Qt::AlignHCenter);

    return layout;
}

QLayout *OpenAutoPage::Settings::resolution_row_widget()
{
    QHBoxLayout *layout = new QHBoxLayout();

    QLabel *label = new QLabel("Resolution");
    layout->addWidget(label, 1);

    QGroupBox *group = new QGroupBox();
    QVBoxLayout *group_layout = new QVBoxLayout(group);

    QRadioButton *res_480_button = new QRadioButton("480p", group);
    res_480_button->setChecked(this->config->openauto_config->getVideoResolution() ==
                               aasdk::proto::enums::VideoResolution::_480p);
    connect(res_480_button, &QRadioButton::clicked, [config = this->config]() {
        config->openauto_config->setVideoResolution(aasdk::proto::enums::VideoResolution::_480p);
    });
    group_layout->addWidget(res_480_button);

    QRadioButton *res_720_button = new QRadioButton("720p", group);
    res_720_button->setChecked(this->config->openauto_config->getVideoResolution() ==
                               aasdk::proto::enums::VideoResolution::_720p);
    connect(res_720_button, &QRadioButton::clicked, [config = this->config]() {
        config->openauto_config->setVideoResolution(aasdk::proto::enums::VideoResolution::_720p);
    });
    group_layout->addWidget(res_720_button);

    QRadioButton *res_1080_button = new QRadioButton("1080p", group);
    res_1080_button->setChecked(this->config->openauto_config->getVideoResolution() ==
                                aasdk::proto::enums::VideoResolution::_1080p);
    connect(res_1080_button, &QRadioButton::clicked, [config = this->config]() {
        config->openauto_config->setVideoResolution(aasdk::proto::enums::VideoResolution::_1080p);
    });
    group_layout->addWidget(res_1080_button);

    layout->addWidget(group, 1, Qt::AlignHCenter);

    return layout;
}

QLayout *OpenAutoPage::Settings::dpi_row_widget()
{
    QHBoxLayout *layout = new QHBoxLayout();

    QLabel *label = new QLabel("DPI");
    layout->addWidget(label, 1);

    layout->addLayout(this->dpi_widget(), 1);

    return layout;
}

QLayout *OpenAutoPage::Settings::dpi_widget()
{
    QHBoxLayout *layout = new QHBoxLayout();

    QSlider *slider = new QSlider(Qt::Orientation::Horizontal);
    slider->setTracking(false);
    slider->setRange(0, 512);
    slider->setValue(this->config->openauto_config->getScreenDPI());
    QLabel *value = new QLabel(QString::number(slider->value()));
    connect(slider, &QSlider::valueChanged, [config = this->config, value](int position) {
        config->openauto_config->setScreenDPI(position);
        value->setText(QString::number(position));
    });
    connect(slider, &QSlider::sliderMoved, [value](int position) {
        value->setText(QString::number(position));
    });

    layout->addStretch(2);
    layout->addWidget(slider, 4);
    layout->addWidget(value, 2);

    return layout;
}

QLayout *OpenAutoPage::Settings::rt_audio_row_widget()
{
    QHBoxLayout *layout = new QHBoxLayout();

    QLabel *label = new QLabel("RtAudio");
    layout->addWidget(label, 1);

    Switch *toggle = new Switch();
    toggle->scale(this->arbiter.layout().scale);
    toggle->setChecked(this->config->openauto_config->getAudioOutputBackendType() ==
                       openauto::configuration::AudioOutputBackendType::RTAUDIO);
    connect(toggle, &Switch::stateChanged, [config = this->config](bool state) {
        config->openauto_config->setAudioOutputBackendType(state
                                                               ? openauto::configuration::AudioOutputBackendType::RTAUDIO
                                                               : openauto::configuration::AudioOutputBackendType::QT);
    });
    layout->addWidget(toggle, 1, Qt::AlignHCenter);

    return layout;
}

QLayout *OpenAutoPage::Settings::audio_channels_row_widget()
{
    QHBoxLayout *layout = new QHBoxLayout();

    QLabel *label = new QLabel("Audio Channels");
    layout->addWidget(label, 1);

    QGroupBox *group = new QGroupBox();
    QVBoxLayout *group_layout = new QVBoxLayout(group);

    QCheckBox *music_button = new QCheckBox("Music", group);
    music_button->setChecked(this->config->openauto_config->musicAudioChannelEnabled());
    connect(music_button, &QCheckBox::toggled,
            [config = this->config](bool checked) { config->openauto_config->setMusicAudioChannelEnabled(checked); });
    group_layout->addWidget(music_button);
    group_layout->addStretch(2);

    QCheckBox *speech_button = new QCheckBox("Speech", group);
    speech_button->setChecked(this->config->openauto_config->speechAudioChannelEnabled());
    connect(speech_button, &QCheckBox::toggled,
            [config = this->config](bool checked) { config->openauto_config->setSpeechAudioChannelEnabled(checked); });
    group_layout->addWidget(speech_button);

    layout->addWidget(group, 1, Qt::AlignHCenter);

    return layout;
}

QLayout *OpenAutoPage::Settings::bluetooth_row_widget()
{
    QHBoxLayout *layout = new QHBoxLayout();

    QLabel *label = new QLabel("Bluetooth");
    layout->addWidget(label, 1);

    Switch *toggle = new Switch();
    toggle->scale(this->arbiter.layout().scale);
    toggle->setChecked(this->config->openauto_config->getBluetoothAdapterType() ==
                       openauto::configuration::BluetoothAdapterType::LOCAL);
    connect(toggle, &Switch::stateChanged, [config = this->config](bool state) {
        config->openauto_config->setBluetoothAdapterType(state ? openauto::configuration::BluetoothAdapterType::LOCAL
                                                               : openauto::configuration::BluetoothAdapterType::NONE);
    });
    layout->addWidget(toggle, 1, Qt::AlignHCenter);

    return layout;
}

QLayout *OpenAutoPage::Settings::autoconnect_row_widget()
{
    QHBoxLayout *layout = new QHBoxLayout();

    QLabel *label = new QLabel("Autoconnect Last Device");
    layout->addWidget(label, 1);

    Switch *toggle = new Switch();
    toggle->scale(this->arbiter.layout().scale);
    toggle->setChecked(this->config->openauto_config->getAutoconnectBluetooth());
    connect(toggle, &Switch::stateChanged, [config = this->config](bool state){
        config->openauto_config->setAutoconnectBluetooth(state);
    });
    layout->addWidget(toggle, 1, Qt::AlignHCenter);

    return layout;
}

QLayout *OpenAutoPage::Settings::connected_indicator_widget()
{
    QHBoxLayout *layout = new QHBoxLayout();

    QLabel *label = new QLabel("Show connection status");
    layout->addWidget(label, 1);

    Switch *toggle = new Switch();
    toggle->scale(this->arbiter.layout().scale);
    toggle->setChecked(this->config->get_show_aa_connected());
    connect(toggle, &Switch::stateChanged, [config = this->config](bool state){
        config->set_show_aa_connected(state);
    });
    layout->addWidget(toggle, 1, Qt::AlignHCenter);

    return layout;
}

QLayout *OpenAutoPage::Settings::touchscreen_row_widget()
{
    QHBoxLayout *layout = new QHBoxLayout();

    QLabel *label = new QLabel("Touchscreen");
    layout->addWidget(label, 1);

    Switch *toggle = new Switch();
    toggle->scale(this->arbiter.layout().scale);
    toggle->setChecked(this->config->openauto_config->getTouchscreenEnabled());
    connect(toggle, &Switch::stateChanged,
            [config = this->config](bool state) { config->openauto_config->setTouchscreenEnabled(state); });
    layout->addWidget(toggle, 1, Qt::AlignHCenter);

    return layout;
}

QCheckBox *OpenAutoPage::Settings::button_checkbox(QString name, QString key,
                                                   aasdk::proto::enums::ButtonCode::Enum code)
{
    QCheckBox *checkbox = new QCheckBox(QString("%1 [%2]").arg(name).arg(key));
    checkbox->setChecked(std::find(this->config->openauto_button_codes.begin(),
                                   this->config->openauto_button_codes.end(),
                                   code) != this->config->openauto_button_codes.end());
    connect(checkbox, &QCheckBox::toggled, [config = this->config, code](bool checked) {
        if (checked) {
            config->openauto_button_codes.push_back(code);
        }
        else {
            config->openauto_button_codes.erase(
                std::remove(config->openauto_button_codes.begin(), config->openauto_button_codes.end(), code),
                config->openauto_button_codes.end());
        }
    });

    return checkbox;
}

QLayout *OpenAutoPage::Settings::buttons_row_widget()
{
    QHBoxLayout *layout = new QHBoxLayout();

    QLabel *label = new QLabel("Buttons");

    QGroupBox *group = new QGroupBox();
    QVBoxLayout *group_layout = new QVBoxLayout(group);

    group_layout->addWidget(this->button_checkbox("Enter", "Enter", aasdk::proto::enums::ButtonCode::ENTER));
    group_layout->addWidget(this->button_checkbox("Left", "Left", aasdk::proto::enums::ButtonCode::LEFT));
    group_layout->addWidget(this->button_checkbox("Right", "Right", aasdk::proto::enums::ButtonCode::RIGHT));
    group_layout->addWidget(this->button_checkbox("Up", "Up", aasdk::proto::enums::ButtonCode::UP));
    group_layout->addWidget(this->button_checkbox("Down", "Down", aasdk::proto::enums::ButtonCode::DOWN));
    group_layout->addWidget(this->button_checkbox("Back", "Esc", aasdk::proto::enums::ButtonCode::BACK));
    group_layout->addWidget(this->button_checkbox("Home", "H", aasdk::proto::enums::ButtonCode::HOME));
    group_layout->addWidget(this->button_checkbox("Phone", "P", aasdk::proto::enums::ButtonCode::PHONE));
    group_layout->addWidget(this->button_checkbox("Call End", "O", aasdk::proto::enums::ButtonCode::CALL_END));
    group_layout->addWidget(this->button_checkbox("Play", "X", aasdk::proto::enums::ButtonCode::PLAY));
    group_layout->addWidget(this->button_checkbox("Pause", "C", aasdk::proto::enums::ButtonCode::PAUSE));
    group_layout->addWidget(this->button_checkbox("Prev Track", "V", aasdk::proto::enums::ButtonCode::PREV));
    group_layout->addWidget(this->button_checkbox("Next Track", "N", aasdk::proto::enums::ButtonCode::NEXT));
    group_layout->addWidget(this->button_checkbox("Toggle Play", "B", aasdk::proto::enums::ButtonCode::TOGGLE_PLAY));
    group_layout->addWidget(this->button_checkbox("Voice", "M", aasdk::proto::enums::ButtonCode::MICROPHONE_1));
    group_layout->addWidget(this->button_checkbox("Scroll", "1/2", aasdk::proto::enums::ButtonCode::SCROLL_WHEEL));

    layout->addWidget(label, 1);
    layout->addWidget(group, 1, Qt::AlignHCenter);

    return layout;
}

OpenAutoPage::OpenAutoPage(Arbiter &arbiter, QWidget *parent)
    : QStackedWidget(parent)
    , Page(arbiter, "Android Auto", "android_auto", true, this)
    , connected_icon_name("android_auto_color")
{
}

void OpenAutoPage::init()
{
    this->config = Config::get_instance();

    // Index 1 of the stack: the AA frame, with the emulator to its right in split view.
    this->split = new QWidget(this);
    this->frame = new OpenAutoFrame(this->split);
    this->snes = new SnesWidget(this->split);
    this->snes->setVisible(false);

    std::function<void(bool)> callback = [frame = this->frame](bool active) { frame->toggle(active); };
    this->worker = new OpenAutoWorker(callback, this->arbiter.theme().mode == Session::Theme::Dark, frame, this->arbiter);

    connect(this->frame, &OpenAutoFrame::resized, this, [this]{ this->worker->update_size(); });
    connect(&this->arbiter, &Arbiter::page_double_tapped, this, [this](Page *page){
        if (page == this)
            this->toggle_split();
    });

    connect(this->frame, &OpenAutoFrame::toggle, [this](bool enable){
        const bool was_active = this->aa_active;
        this->aa_active = enable;
        // New session while in split view: it starts with the full-width layout, so give the
        // phone the inset right away.
        if (enable && !was_active && !this->restarting && this->split_target)
            this->send_ui_inset();
        if (this->restarting) {
            // Toggle in progress: the frozen AA picture stays until the first new frame.
            if (enable)
                this->finish_restart();
            else
                this->setCurrentIndex(1);
        }
        else {
            // In split view stay on the split, so the emulator keeps running while AA is away.
            this->setCurrentIndex((enable || this->split_target) ? 1 : 0);
        }

        if (Config::get_instance()->get_show_aa_connected()) {
            auto icon = this->button()->icon();
            if (enable)
                icon.addFile(QString(":/icons/%1.svg").arg(this->connected_icon_name), QSize(), QIcon::Active, QIcon::On);
            else
                icon.addFile(QString(":/icons/%1.svg").arg(this->icon_name()), QSize(), QIcon::Active, QIcon::Off);
            this->button()->setIcon(icon);
        }
    });
    
    AAHandler *aa_handler = this->arbiter.android_auto().handler;
    connect(&this->arbiter, &Arbiter::mode_changed, [this, aa_handler](Session::Theme::Mode mode){
        aa_handler->setNightMode(mode == Session::Theme::Dark);
    });

    this->addWidget(this->connect_msg());
    this->addWidget(this->split);
}

void OpenAutoPage::resizeEvent(QResizeEvent *event)
{
    QStackedWidget::resizeEvent(event);
    this->layout_split();
}

void OpenAutoPage::layout_split()
{
    const QSize size = this->size();
    // AA keeps the full height; in split view it gets the left 2/3, the emulator the rest.
    // The emulator always sits on the right third and is only shown in split view. During a
    // toggle it stays as it was (on top of the frame) until AA shows its new layout.
    const int split_x = size.width() * 2 / 3;
    this->split->resize(size);
    this->frame->setGeometry(0, 0, this->split_target ? split_x : size.width(), size.height());
    this->snes->setGeometry(split_x, 0, size.width() - split_x, size.height());
    this->snes->raise();
    // The frame's resize event triggers worker->update_size().
}

void OpenAutoPage::send_ui_inset()
{
    DASH_LOG(info) << "[OpenAutoPage] UI inset right: " << this->worker->ui_inset_right() << " px";
    // Forced: a new session starts without insets, whatever was sent to the previous one.
    this->worker->update_ui_inset(true);
}

void OpenAutoPage::finish_restart()
{
    if (!this->restarting)
        return;
    this->restarting = false;
    DASH_LOG(info) << "[OpenAutoPage] Layout switched: " << (this->split_target ? "split view" : "full width");
    this->snes->setVisible(this->split_target);
    this->layout_split();
    this->setCurrentIndex((this->aa_active || this->split_target) ? 1 : 0);
    // After a restart the new session has the full-width layout: narrow it for split view.
    if (this->aa_active && this->split_target && qgetenv("DASH_AA_RESIZE") == "restart")
        this->send_ui_inset();
}

void OpenAutoPage::toggle_split()
{
    if (this->restarting) {
        DASH_LOG(info) << "[OpenAutoPage] Toggle ignored: Android Auto is still restarting.";
        return;
    }

    // Experiment: only send UpdateUiConfigRequest (0x8009) to the running session and leave dash's
    // layout alone, to see on the full AA picture whether and how the phone reacts.
    // DASH_UICONFIG_RIGHT / _LEFT / _TOP / _BOTTOM: insets in video pixels (default right 640 = 1/3 of 1920).
    if (qgetenv("DASH_UICONFIG_EXPERIMENT") == "1" && this->aa_active) {
        auto env_px = [](const char *name, uint32_t fallback) {
            bool ok = false;
            const uint32_t value = qgetenv(name).toUInt(&ok);
            return ok ? value : fallback;
        };
        this->ui_config_inset = !this->ui_config_inset;
        const uint32_t top = this->ui_config_inset ? env_px("DASH_UICONFIG_TOP", 0) : 0;
        const uint32_t bottom = this->ui_config_inset ? env_px("DASH_UICONFIG_BOTTOM", 0) : 0;
        const uint32_t left = this->ui_config_inset ? env_px("DASH_UICONFIG_LEFT", 0) : 0;
        const uint32_t right = this->ui_config_inset ? env_px("DASH_UICONFIG_RIGHT", 640) : 0;
        DASH_LOG(info) << "[OpenAutoPage] UI config experiment: " << (this->ui_config_inset ? "inset" : "no inset")
                       << " t/b/l/r " << top << "/" << bottom << "/" << left << "/" << right;
        this->worker->send_ui_config(top, bottom, left, right);
        return;
    }
    this->split_target = !this->split_target;
    DASH_LOG(info) << "[OpenAutoPage] " << (this->split_target ? "Split view (AA + SNES)" : "Full-width Android Auto");

    if (!this->aa_active) {
        // No phone: just show or leave the emulator. The margins apply at the next connect.
        this->snes->setVisible(this->split_target);
        this->layout_split();
        this->setCurrentIndex(this->split_target ? 1 : 0);
        return;
    }

    this->restarting = true;
    const int id = ++this->restart_id;

    if (qgetenv("DASH_AA_RESIZE") != "restart") {
        // Live: the phone re-lays out its UI in the running session (UpdateUiConfig, 0x8009).
        // Crop, video plane and emulator switch together once it confirmed (0x800A).
        this->worker->defer_layout();
        this->layout_split();
        this->worker->update_size();  // sends the new UI inset (once, if it changed)
        DASH_LOG(info) << "[OpenAutoPage] UI inset right: " << this->worker->ui_inset_right() << " px";
        // The video output switches after 2 s without confirmation; this only guards the page.
        QTimer::singleShot(3000, this, [this, id]{
            if (id == this->restart_id)
                this->finish_restart();
        });
        return;
    }

    // Restart (DASH_AA_RESIZE=restart): freeze the AA picture, resize the frame, reconnect; picture,
    // crop, plane and emulator switch together with the new session's first frame.
    this->worker->hold_video();
    this->layout_split();
    this->worker->update_size();
    this->worker->restart_session();
    // If the phone ignored the request, reconnect Bluetooth: it then redoes the whole handshake.
    QTimer::singleShot(10000, this, [this, id]{
        if (this->restarting && id == this->restart_id && !this->aa_active)
            this->worker->reconnect_bluetooth();
    });
    // Never stay stuck: switch the layout anyway if AA is not back (the video output gives up at 25 s).
    QTimer::singleShot(26000, this, [this, id]{
        if (id == this->restart_id)
            this->finish_restart();
    });
}

QWidget *OpenAutoPage::connect_msg()
{
    QWidget *widget = new QWidget(this);
    QVBoxLayout *layout = new QVBoxLayout(widget);
    layout->setContentsMargins(0, 0, 0, 0);

    QLabel *label = new QLabel("Connect Device to Start Android Auto", widget);
    label->setAlignment(Qt::AlignCenter);

    QHBoxLayout *layout2 = new QHBoxLayout();
    layout2->setContentsMargins(0, 0, 0, 0);
    layout2->setSpacing(0);

    Dialog *dialog = new Dialog(this->arbiter, true, this->window());
    dialog->set_body(new OpenAutoPage::Settings(this->arbiter, this));
    QPushButton *save_button = new QPushButton("save");
    connect(save_button, &QPushButton::clicked, [this]() {
        this->config->openauto_config->setButtonCodes(this->config->openauto_button_codes);
        this->config->openauto_config->save();
    });
    dialog->set_button(save_button);

    QPushButton *settings_button = new QPushButton(widget);
    settings_button->setFlat(true);
    this->arbiter.forge().iconize("settings", settings_button, 24);
    connect(settings_button, &QPushButton::clicked, [dialog]() { dialog->open(); });

    layout2->addStretch();
    layout2->addWidget(settings_button);

    layout->addLayout(layout2);
    layout->addStretch();
    layout->addWidget(label);
    layout->addStretch();

    return widget;
}
