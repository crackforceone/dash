#pragma once

#include <QtWidgets>
#include <QAudioOutput>
#include <QElapsedTimer>
#include <atomic>

struct libevdev;

// Gamepad state from evdev, as a libretro joypad bitmask (bit n = RETRO_DEVICE_ID_JOYPAD_n).
// Lives in the GUI thread; the emulator thread only reads buttons().
class GamepadInput : public QObject {
    Q_OBJECT

   public:
    explicit GamepadInput(QObject *parent = nullptr);
    ~GamepadInput();

    uint16_t buttons() const { return this->buttons_.load(); }
    QString device_name() const { return this->name_; }

   signals:
    void device_changed(QString name);
    // Select + R (+1) or Select + L (-1): switch to the next or previous game.
    void cycle(int direction);

   private:
    void scan();
    void close_device();
    void read_events();
    void handle(unsigned type, unsigned code, int value);
    void set_bit(int id, bool on);

    QTimer scan_timer_;
    QSocketNotifier *notifier_ = nullptr;
    struct libevdev *dev_ = nullptr;
    int fd_ = -1;
    QString name_;
    std::atomic<uint16_t> buttons_{0};
    // Dpad state from hat and left stick, combined so either works.
    uint16_t hat_ = 0;
    uint16_t stick_ = 0;
    uint16_t keys_ = 0;
    // Buttons of a Select combo, hidden from the game until they are released.
    uint16_t suppress_ = 0;
};

// Minimal libretro frontend for one core and one game. Runs in its own thread.
class LibretroCore : public QObject {
    Q_OBJECT

   public:
    LibretroCore(GamepadInput *input);
    ~LibretroCore();

   public slots:
    // Loads core and ROM on first call, then runs frames until pause().
    void resume(QString core_path, QString rom_path);
    void pause();
    void shutdown();
    // Saves and unloads the current game, then loads and runs rom_path.
    void switch_game(QString core_path, QString rom_path);

   signals:
    void frame_ready(QImage frame, double aspect);
    void status(QString message);

   private:
    bool load(const QString &core_path, const QString &rom_path);
    void tick();
    void save_sram();
    void load_sram();

    // libretro callbacks (C function pointers without user data: one active core).
    static bool env_cb(unsigned cmd, void *data);
    static void video_cb(const void *data, unsigned width, unsigned height, size_t pitch);
    static void audio_sample_cb(int16_t left, int16_t right);
    static size_t audio_batch_cb(const int16_t *data, size_t frames);
    static void input_poll_cb();
    static int16_t input_state_cb(unsigned port, unsigned device, unsigned index, unsigned id);
    static LibretroCore *instance_;

    struct Api;
    Api *api_ = nullptr;
    void *handle_ = nullptr;
    bool loaded_ = false;
    bool failed_ = false;

    GamepadInput *input_;
    QByteArray rom_data_;
    QByteArray rom_path_;
    QString sram_path_;
    QByteArray system_dir_;
    QByteArray save_dir_;
    int pixel_format_ = 0;  // RETRO_PIXEL_FORMAT_0RGB1555
    double fps_ = 60.0;
    double aspect_ = 4.0 / 3.0;

    QTimer *timer_ = nullptr;
    QElapsedTimer clock_;
    double next_frame_ms_ = 0;

    QAudioOutput *audio_ = nullptr;
    QIODevice *audio_io_ = nullptr;
    QByteArray audio_buffer_;
};

// Shows the emulator. The core starts when the widget is shown and pauses when it is hidden.
class SnesWidget : public QWidget {
    Q_OBJECT

   public:
    explicit SnesWidget(QWidget *parent = nullptr);
    ~SnesWidget();

   protected:
    void showEvent(QShowEvent *event) override;
    void hideEvent(QHideEvent *event) override;
    void paintEvent(QPaintEvent *event) override;

   private:
    static QStringList list_roms();
    static QString find_rom();
    void cycle_game(int direction);

    GamepadInput *input_;
    QThread thread_;
    LibretroCore *core_;
    QImage frame_;
    double aspect_ = 4.0 / 3.0;
    QString status_;
    QString pad_name_;
    QString banner_;  // name of the game just switched to, shown briefly
    QTimer banner_timer_;
};
