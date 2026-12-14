#pragma once

#include <QtWidgets>
#include <atomic>
#include <thread>

#include "aasdk/TCP/TCPWrapper.hpp"
#include "aasdk/USB/AccessoryModeQueryChain.hpp"
#include "aasdk/USB/AccessoryModeQueryChainFactory.hpp"
#include "aasdk/USB/AccessoryModeQueryFactory.hpp"
#include "aasdk/USB/ConnectedAccessoriesEnumerator.hpp"
#include "aasdk/USB/USBHub.hpp"
#include "app/config.hpp"
#include "app/widgets/switch.hpp"
#include "app/widgets/dialog.hpp"
#include "openauto/App.hpp"
#include "openauto/Configuration/Configuration.hpp"
#include "openauto/Configuration/IConfiguration.hpp"
#include "openauto/Configuration/RecentAddressesList.hpp"
#include "openauto/Service/AndroidAutoEntityFactory.hpp"
#include "openauto/Service/ServiceFactory.hpp"


#include "app/pages/page.hpp"

#include "DashLog.hpp"

class Arbiter;

class OpenAutoWorker : public QObject {
    Q_OBJECT

   public:
    OpenAutoWorker(std::function<void(bool)> callback, bool night_mode, QWidget *frame, Arbiter &arbiter);
    ~OpenAutoWorker();

    inline void start() { this->app->waitForDevice(true); }
    inline void set_opacity(unsigned int alpha) { this->service_factory.setOpacity(alpha); }
    inline void update_size() { this->service_factory.resize(); }
    inline void send_key_event(QKeyEvent *event) { this->service_factory.sendKeyEvent(event); }
   private:
    void create_usb_workers();
    void create_io_service_workers();
    void handleSuspendResume(bool before);

    // Resume sequencer: runs every kResumeTickMs after a resume until Android Auto is back.
    // Everything that does not depend on something else starts at once and in parallel:
    // listener, Bluetooth reconnect (as soon as the adapter is back), hotspot start (as soon as
    // wlan0 is back), audio-chain check. Each stage is logged relative to the resume signal.
    void resumeTick();
    void resumeTickBluetooth(qint64 elapsed);
    void resumeTickHotspot(qint64 elapsed);
    void resumeTickAudio(qint64 elapsed);
    void resumeTickPhoneOnHotspot();
    void stopResumeSequence(const std::string &reason);
    QString wlan0IPv4() const;

    libusb_context *usb_context;
    boost::asio::io_service io_service;
    boost::asio::io_service::work work;
    std::shared_ptr<openauto::configuration::Configuration> configuration;
    aasdk::tcp::TCPWrapper tcp_wrapper;
    aasdk::usb::USBWrapper usb_wrapper;
    aasdk::usb::AccessoryModeQueryFactory query_factory;
    aasdk::usb::AccessoryModeQueryChainFactory query_chain_factory;
    openauto::service::ServiceFactory service_factory;
    openauto::service::AndroidAutoEntityFactory android_auto_entity_factory;
    std::shared_ptr<aasdk::usb::USBHub> usb_hub;
    std::shared_ptr<aasdk::usb::ConnectedAccessoriesEnumerator> connected_accessories_enumerator;
    std::shared_ptr<openauto::App> app;
    std::vector<std::thread> thread_pool;
    QTimer *resume_timer_ = nullptr;
    QProcess *hotspot_process_ = nullptr;
    QProcess *audio_process_ = nullptr;
    QString hotspot_connection_;
    bool resume_running_ = false;
    bool wlan0_seen_ = false;
    bool hotspot_up_ = false;
    bool hotspot_kick_done_ = false;   // stop trying to start the hotspot ourselves
    int hotspot_kicks_ = 0;
    qint64 hotspot_last_kick_ = 0;
    bool bt_adapter_ready_ = false;
    int bt_attempts_ = 0;
    qint64 bt_last_attempt_ = 0;
    qint64 audio_last_check_ = 0;
    bool phone_on_hotspot_ = false;
    std::atomic<bool> audio_gate_open_{true};
};

class OpenAutoFrame : public QWidget {
    Q_OBJECT

   public:
    OpenAutoFrame(QWidget *parent);

   protected:
    inline void enterEvent(QEvent *) { this->setFocus(); }

   signals:
    void toggle(bool enable);
};

class OpenAutoPage : public QStackedWidget, public Page {
    Q_OBJECT

   public:
    OpenAutoPage(Arbiter &arbiter, QWidget *parent = nullptr);
    void init() override;

   protected:
    void resizeEvent(QResizeEvent *event);

   private:
    class Settings : public QWidget {
       public:
        Settings(Arbiter &arbiter, QWidget *parent = nullptr);

       protected:
        QSize sizeHint() const override;

       private:
        QLayout *settings_widget();
        QLayout *rhd_row_widget();
        QLayout *frame_rate_row_widget();
        QLayout *resolution_row_widget();
        QLayout *dpi_row_widget();
        QLayout *dpi_widget();
        QLayout *rt_audio_row_widget();
        QLayout *audio_channels_row_widget();
        QLayout *bluetooth_row_widget();
        QLayout *autoconnect_row_widget();
        QLayout *touchscreen_row_widget();
        QLayout *connected_indicator_widget();
        QCheckBox *button_checkbox(QString name, QString key, aasdk::proto::enums::ButtonCode::Enum code);
        QLayout *buttons_row_widget();

        Arbiter &arbiter;
        Config *config;
    };

    QWidget *connect_msg();

    Config *config;
    OpenAutoFrame *frame;
    OpenAutoWorker *worker;
    const QString connected_icon_name;
};
