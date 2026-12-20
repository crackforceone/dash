#include "app/widgets/snes.hpp"

#include <dlfcn.h>
#include <fcntl.h>
#include <unistd.h>
#include <cerrno>
#include <cstdarg>
#include <cstdio>
#include <cstring>

#include <libevdev/libevdev.h>

#include "app/config.hpp"
#include "app/widgets/libretro.h"
#include "DashLog.hpp"

namespace {

// Debian/Ubuntu package libretro-snes9x. DASH_SNES_CORE overrides.
const char *kCoreCandidates[] = {
    "/usr/lib/aarch64-linux-gnu/libretro/snes9x_libretro.so",
    "/usr/lib/libretro/snes9x_libretro.so",
    "/usr/local/lib/libretro/snes9x_libretro.so",
};

QString find_core()
{
    const QByteArray env = qgetenv("DASH_SNES_CORE");
    if (!env.isEmpty())
        return QString::fromLocal8Bit(env);
    for (const char *path : kCoreCandidates) {
        if (QFile::exists(path))
            return path;
    }
    return QString();
}

QString data_dir()
{
    QString dir = QDir::homePath() + "/.config/dash/snes";
    QDir().mkpath(dir);
    return dir;
}

void log_cb(enum retro_log_level level, const char *fmt, ...)
{
    if (level < RETRO_LOG_WARN)
        return;
    char buffer[512];
    va_list args;
    va_start(args, fmt);
    vsnprintf(buffer, sizeof(buffer), fmt, args);
    va_end(args);
    QString line = QString::fromLocal8Bit(buffer).trimmed();
    DASH_LOG(warning) << "[Snes] core: " << line.toStdString();
}

}  // namespace

/////////////////////////////////////////////////////////////////////////////
// GamepadInput

GamepadInput::GamepadInput(QObject *parent) : QObject(parent)
{
    this->scan_timer_.setInterval(3000);
    connect(&this->scan_timer_, &QTimer::timeout, this, &GamepadInput::scan);
    this->scan();
    this->scan_timer_.start();
}

GamepadInput::~GamepadInput()
{
    this->close_device();
}

void GamepadInput::scan()
{
    if (this->dev_ != nullptr)
        return;

    bool permission_denied = false;
    QDir input_dir("/dev/input");
    for (const QString &entry : input_dir.entryList({"event*"}, QDir::System, QDir::Name)) {
        const QByteArray path = input_dir.filePath(entry).toLocal8Bit();
        int fd = ::open(path.constData(), O_RDONLY | O_NONBLOCK | O_CLOEXEC);
        if (fd < 0) {
            if (errno == EACCES)
                permission_denied = true;
            continue;
        }
        struct libevdev *dev = nullptr;
        if (libevdev_new_from_fd(fd, &dev) < 0) {
            ::close(fd);
            continue;
        }
        if (libevdev_has_event_code(dev, EV_KEY, BTN_SOUTH) || libevdev_has_event_code(dev, EV_KEY, BTN_JOYSTICK)) {
            this->dev_ = dev;
            this->fd_ = fd;
            this->name_ = QString::fromUtf8(libevdev_get_name(dev));
            this->notifier_ = new QSocketNotifier(fd, QSocketNotifier::Read, this);
            connect(this->notifier_, &QSocketNotifier::activated, this, &GamepadInput::read_events);
            DASH_LOG(info) << "[Snes] gamepad: " << this->name_.toStdString() << " (" << path.constData() << ")";
            emit device_changed(this->name_);
            return;
        }
        libevdev_free(dev);
        ::close(fd);
    }

    static bool warned = false;
    if (permission_denied && !warned) {
        warned = true;
        DASH_LOG(warning) << "[Snes] no access to some /dev/input/event* devices; add the user to the 'input' group "
                             "if the gamepad is not found.";
    }
}

void GamepadInput::close_device()
{
    if (this->notifier_ != nullptr) {
        this->notifier_->setEnabled(false);
        this->notifier_->deleteLater();
        this->notifier_ = nullptr;
    }
    if (this->dev_ != nullptr) {
        libevdev_free(this->dev_);
        this->dev_ = nullptr;
    }
    if (this->fd_ >= 0) {
        ::close(this->fd_);
        this->fd_ = -1;
    }
    this->hat_ = this->stick_ = this->keys_ = 0;
    this->buttons_ = 0;
    if (!this->name_.isEmpty()) {
        this->name_.clear();
        emit device_changed(QString());
    }
}

void GamepadInput::read_events()
{
    struct input_event ev;
    int rc;
    do {
        rc = libevdev_next_event(this->dev_, LIBEVDEV_READ_FLAG_NORMAL, &ev);
        if (rc == LIBEVDEV_READ_STATUS_SYNC) {
            // Dropped events: replay the device state.
            while (rc == LIBEVDEV_READ_STATUS_SYNC) {
                this->handle(ev.type, ev.code, ev.value);
                rc = libevdev_next_event(this->dev_, LIBEVDEV_READ_FLAG_SYNC, &ev);
            }
        }
        else if (rc == LIBEVDEV_READ_STATUS_SUCCESS) {
            this->handle(ev.type, ev.code, ev.value);
        }
    } while (rc == LIBEVDEV_READ_STATUS_SUCCESS || rc == LIBEVDEV_READ_STATUS_SYNC);

    if (rc != -EAGAIN) {
        DASH_LOG(info) << "[Snes] gamepad gone (" << strerror(-rc) << ")";
        this->close_device();
    }
}

void GamepadInput::set_bit(int id, bool on)
{
    if (on)
        this->keys_ |= (1u << id);
    else
        this->keys_ &= ~(1u << id);
}

void GamepadInput::handle(unsigned type, unsigned code, int value)
{
    const uint16_t up = 1u << RETRO_DEVICE_ID_JOYPAD_UP, down = 1u << RETRO_DEVICE_ID_JOYPAD_DOWN;
    const uint16_t left = 1u << RETRO_DEVICE_ID_JOYPAD_LEFT, right = 1u << RETRO_DEVICE_ID_JOYPAD_RIGHT;

    if (type == EV_KEY) {
        const uint16_t before = this->keys_;
        const bool on = value != 0;
        // Positional mapping: the bottom face button is SNES B, right is A, top is X, left is Y.
        switch (code) {
            case BTN_SOUTH: this->set_bit(RETRO_DEVICE_ID_JOYPAD_B, on); break;
            case BTN_EAST: this->set_bit(RETRO_DEVICE_ID_JOYPAD_A, on); break;
            case BTN_NORTH: this->set_bit(RETRO_DEVICE_ID_JOYPAD_X, on); break;
            case BTN_WEST: this->set_bit(RETRO_DEVICE_ID_JOYPAD_Y, on); break;
            case BTN_TL: case BTN_TL2: this->set_bit(RETRO_DEVICE_ID_JOYPAD_L, on); break;
            case BTN_TR: case BTN_TR2: this->set_bit(RETRO_DEVICE_ID_JOYPAD_R, on); break;
            case BTN_SELECT: this->set_bit(RETRO_DEVICE_ID_JOYPAD_SELECT, on); break;
            case BTN_START: this->set_bit(RETRO_DEVICE_ID_JOYPAD_START, on); break;
            case BTN_DPAD_UP: this->set_bit(RETRO_DEVICE_ID_JOYPAD_UP, on); break;
            case BTN_DPAD_DOWN: this->set_bit(RETRO_DEVICE_ID_JOYPAD_DOWN, on); break;
            case BTN_DPAD_LEFT: this->set_bit(RETRO_DEVICE_ID_JOYPAD_LEFT, on); break;
            case BTN_DPAD_RIGHT: this->set_bit(RETRO_DEVICE_ID_JOYPAD_RIGHT, on); break;
            default: break;
        }

        // Select + R / Select + L switch games. The combo's buttons do not reach the game.
        const uint16_t select = 1u << RETRO_DEVICE_ID_JOYPAD_SELECT;
        const uint16_t l = 1u << RETRO_DEVICE_ID_JOYPAD_L, r = 1u << RETRO_DEVICE_ID_JOYPAD_R;
        const uint16_t pressed = this->keys_ & ~before;
        if ((this->keys_ & select) && (pressed & (l | r))) {
            this->suppress_ = select | l | r;
            emit cycle((pressed & r) ? 1 : -1);
        }
        if ((this->keys_ & (select | l | r)) == 0)
            this->suppress_ = 0;
    }
    else if (type == EV_ABS) {
        if (code == ABS_HAT0X) {
            this->hat_ &= ~(left | right);
            if (value < 0) this->hat_ |= left;
            if (value > 0) this->hat_ |= right;
        }
        else if (code == ABS_HAT0Y) {
            this->hat_ &= ~(up | down);
            if (value < 0) this->hat_ |= up;
            if (value > 0) this->hat_ |= down;
        }
        else if (code == ABS_X || code == ABS_Y) {
            const struct input_absinfo *info = libevdev_get_abs_info(this->dev_, code);
            if (info != nullptr && info->maximum > info->minimum) {
                const int center = (info->minimum + info->maximum) / 2;
                const int threshold = (info->maximum - info->minimum) / 4;
                const uint16_t neg = code == ABS_X ? left : up;
                const uint16_t pos = code == ABS_X ? right : down;
                this->stick_ &= ~(neg | pos);
                if (value < center - threshold) this->stick_ |= neg;
                if (value > center + threshold) this->stick_ |= pos;
            }
        }
    }
    this->buttons_ = (this->keys_ & ~this->suppress_) | this->hat_ | this->stick_;
}

/////////////////////////////////////////////////////////////////////////////
// LibretroCore

struct LibretroCore::Api {
    void (*init)();
    void (*deinit)();
    unsigned (*api_version)();
    void (*get_system_info)(retro_system_info *);
    void (*get_system_av_info)(retro_system_av_info *);
    void (*set_environment)(retro_environment_t);
    void (*set_video_refresh)(retro_video_refresh_t);
    void (*set_audio_sample)(retro_audio_sample_t);
    void (*set_audio_sample_batch)(retro_audio_sample_batch_t);
    void (*set_input_poll)(retro_input_poll_t);
    void (*set_input_state)(retro_input_state_t);
    void (*set_controller_port_device)(unsigned, unsigned);
    void (*run)();
    bool (*load_game)(const retro_game_info *);
    void (*unload_game)();
    void *(*get_memory_data)(unsigned);
    size_t (*get_memory_size)(unsigned);
};

LibretroCore *LibretroCore::instance_ = nullptr;

LibretroCore::LibretroCore(GamepadInput *input) : QObject(), input_(input) {}

LibretroCore::~LibretroCore()
{
    this->shutdown();
}

bool LibretroCore::load(const QString &core_path, const QString &rom_path)
{
    if (core_path.isEmpty()) {
        emit status("SNES core not found.\nInstall libretro-snes9x.");
        return false;
    }
    if (rom_path.isEmpty()) {
        emit status("No ROM.\nPut a .sfc/.smc file in ~/roms/snes.");
        return false;
    }

    this->handle_ = dlopen(core_path.toLocal8Bit().constData(), RTLD_LAZY | RTLD_LOCAL);
    if (this->handle_ == nullptr) {
        DASH_LOG(error) << "[Snes] dlopen failed: " << dlerror();
        emit status("Could not load the SNES core.");
        return false;
    }

    this->api_ = new Api();
    bool ok = true;
    auto sym = [this, &ok](const char *name) {
        void *p = dlsym(this->handle_, name);
        if (p == nullptr) {
            DASH_LOG(error) << "[Snes] core lacks " << name;
            ok = false;
        }
        return p;
    };
#define LOAD_SYM(field, name) this->api_->field = reinterpret_cast<decltype(this->api_->field)>(sym(name))
    LOAD_SYM(init, "retro_init");
    LOAD_SYM(deinit, "retro_deinit");
    LOAD_SYM(api_version, "retro_api_version");
    LOAD_SYM(get_system_info, "retro_get_system_info");
    LOAD_SYM(get_system_av_info, "retro_get_system_av_info");
    LOAD_SYM(set_environment, "retro_set_environment");
    LOAD_SYM(set_video_refresh, "retro_set_video_refresh");
    LOAD_SYM(set_audio_sample, "retro_set_audio_sample");
    LOAD_SYM(set_audio_sample_batch, "retro_set_audio_sample_batch");
    LOAD_SYM(set_input_poll, "retro_set_input_poll");
    LOAD_SYM(set_input_state, "retro_set_input_state");
    LOAD_SYM(set_controller_port_device, "retro_set_controller_port_device");
    LOAD_SYM(run, "retro_run");
    LOAD_SYM(load_game, "retro_load_game");
    LOAD_SYM(unload_game, "retro_unload_game");
    LOAD_SYM(get_memory_data, "retro_get_memory_data");
    LOAD_SYM(get_memory_size, "retro_get_memory_size");
#undef LOAD_SYM
    if (!ok || this->api_->api_version() != RETRO_API_VERSION) {
        emit status("Unsupported SNES core.");
        return false;
    }

    instance_ = this;
    this->save_dir_ = data_dir().toLocal8Bit();
    this->system_dir_ = this->save_dir_;

    this->api_->set_environment(&LibretroCore::env_cb);
    this->api_->init();
    this->api_->set_video_refresh(&LibretroCore::video_cb);
    this->api_->set_audio_sample(&LibretroCore::audio_sample_cb);
    this->api_->set_audio_sample_batch(&LibretroCore::audio_batch_cb);
    this->api_->set_input_poll(&LibretroCore::input_poll_cb);
    this->api_->set_input_state(&LibretroCore::input_state_cb);

    retro_system_info sys_info{};
    this->api_->get_system_info(&sys_info);

    retro_game_info game{};
    this->rom_path_ = rom_path.toLocal8Bit();
    game.path = this->rom_path_.constData();
    if (!sys_info.need_fullpath) {
        QFile rom(rom_path);
        if (!rom.open(QIODevice::ReadOnly)) {
            emit status("Could not read the ROM.");
            return false;
        }
        // Kept for the core's lifetime: cores may point into it.
        this->rom_data_ = rom.readAll();
        game.data = this->rom_data_.constData();
        game.size = this->rom_data_.size();
    }
    if (!this->api_->load_game(&game)) {
        emit status("The core could not load the ROM.");
        return false;
    }
    this->loaded_ = true;
    this->api_->set_controller_port_device(0, RETRO_DEVICE_JOYPAD);

    retro_system_av_info av{};
    this->api_->get_system_av_info(&av);
    this->fps_ = av.timing.fps > 1 ? av.timing.fps : 60.0;
    this->aspect_ = av.geometry.aspect_ratio > 0 ? av.geometry.aspect_ratio
                                                 : double(av.geometry.base_width) / av.geometry.base_height;

    this->sram_path_ = data_dir() + "/" + QFileInfo(rom_path).completeBaseName() + ".srm";
    this->load_sram();

    QAudioFormat format;
    format.setSampleRate(qRound(av.timing.sample_rate > 0 ? av.timing.sample_rate : 32040.0));
    format.setChannelCount(2);
    format.setSampleSize(16);
    format.setCodec("audio/pcm");
    format.setByteOrder(QAudioFormat::LittleEndian);
    format.setSampleType(QAudioFormat::SignedInt);
    this->audio_ = new QAudioOutput(format, this);
    // ~100 ms: enough to ride out timer jitter, short enough to keep the sound in sync.
    this->audio_->setBufferSize(format.bytesForDuration(100000));
    this->audio_io_ = this->audio_->start();

    this->timer_ = new QTimer(this);
    this->timer_->setTimerType(Qt::PreciseTimer);
    this->timer_->setInterval(2);
    connect(this->timer_, &QTimer::timeout, this, &LibretroCore::tick);

    DASH_LOG(info) << "[Snes] " << sys_info.library_name << " " << sys_info.library_version << " running "
                   << rom_path.toStdString() << " at " << this->fps_ << " fps, " << format.sampleRate() << " Hz";
    emit status(QString());
    return true;
}

void LibretroCore::resume(QString core_path, QString rom_path)
{
    if (this->failed_)
        return;
    if (!this->loaded_ && !this->load(core_path, rom_path)) {
        this->failed_ = true;
        return;
    }
    if (this->audio_ != nullptr && this->audio_->state() == QAudio::SuspendedState)
        this->audio_->resume();
    this->clock_.start();
    this->next_frame_ms_ = 0;
    this->timer_->start();
}

void LibretroCore::pause()
{
    if (!this->loaded_)
        return;
    this->timer_->stop();
    if (this->audio_ != nullptr)
        this->audio_->suspend();
    this->save_sram();
}

void LibretroCore::shutdown()
{
    if (this->loaded_) {
        if (this->timer_ != nullptr)
            this->timer_->stop();
        this->save_sram();
        this->api_->unload_game();
        this->loaded_ = false;
    }
    delete this->timer_;
    this->timer_ = nullptr;
    this->audio_buffer_.clear();
    this->rom_data_.clear();
    if (this->audio_ != nullptr) {
        this->audio_->stop();
        delete this->audio_;
        this->audio_ = nullptr;
        this->audio_io_ = nullptr;
    }
    if (this->handle_ != nullptr) {
        if (this->api_ != nullptr && this->api_->deinit != nullptr && instance_ == this)
            this->api_->deinit();
        dlclose(this->handle_);
        this->handle_ = nullptr;
    }
    delete this->api_;
    this->api_ = nullptr;
    if (instance_ == this)
        instance_ = nullptr;
}

void LibretroCore::switch_game(QString core_path, QString rom_path)
{
    // Only requested while the emulator is on screen (a pause() queued after this one still applies).
    this->shutdown();  // saves the current game's SRAM
    this->failed_ = false;  // a broken ROM must not block switching to the next one
    DASH_LOG(info) << "[Snes] switching to " << rom_path.toStdString();
    this->resume(core_path, rom_path);
}

void LibretroCore::tick()
{
    // Run frames at the core's own rate (60.1 fps for NTSC), independent of the timer's period.
    const double now = this->clock_.nsecsElapsed() / 1e6;
    const double period = 1000.0 / this->fps_;
    if (now - this->next_frame_ms_ > 5 * period)
        this->next_frame_ms_ = now;  // fell far behind (paused, stall): don't fast-forward
    while (now >= this->next_frame_ms_) {
        this->api_->run();
        this->next_frame_ms_ += period;
    }

    if (this->audio_io_ != nullptr && !this->audio_buffer_.isEmpty()) {
        // Drop what does not fit rather than block: a full buffer means we run slightly fast.
        const int free_bytes = this->audio_->bytesFree() & ~3;
        const int n = qMin(free_bytes, this->audio_buffer_.size());
        if (n > 0)
            this->audio_io_->write(this->audio_buffer_.constData(), n);
    }
    this->audio_buffer_.clear();
}

void LibretroCore::save_sram()
{
    if (!this->loaded_ || this->sram_path_.isEmpty())
        return;
    const size_t size = this->api_->get_memory_size(RETRO_MEMORY_SAVE_RAM);
    void *data = this->api_->get_memory_data(RETRO_MEMORY_SAVE_RAM);
    if (size == 0 || data == nullptr)
        return;
    QSaveFile file(this->sram_path_);
    if (file.open(QIODevice::WriteOnly)) {
        file.write(static_cast<const char *>(data), size);
        file.commit();
    }
}

void LibretroCore::load_sram()
{
    const size_t size = this->api_->get_memory_size(RETRO_MEMORY_SAVE_RAM);
    void *data = this->api_->get_memory_data(RETRO_MEMORY_SAVE_RAM);
    QFile file(this->sram_path_);
    if (size == 0 || data == nullptr || !file.open(QIODevice::ReadOnly))
        return;
    const QByteArray saved = file.read(size);
    memcpy(data, saved.constData(), saved.size());
}

bool LibretroCore::env_cb(unsigned cmd, void *data)
{
    LibretroCore *self = instance_;
    switch (cmd) {
        case RETRO_ENVIRONMENT_GET_CAN_DUPE:
            *static_cast<bool *>(data) = true;
            return true;
        case RETRO_ENVIRONMENT_SET_PIXEL_FORMAT: {
            const auto format = *static_cast<const retro_pixel_format *>(data);
            if (format != RETRO_PIXEL_FORMAT_0RGB1555 && format != RETRO_PIXEL_FORMAT_XRGB8888 &&
                format != RETRO_PIXEL_FORMAT_RGB565)
                return false;
            self->pixel_format_ = format;
            return true;
        }
        case RETRO_ENVIRONMENT_GET_SYSTEM_DIRECTORY:
            *static_cast<const char **>(data) = self->system_dir_.constData();
            return true;
        case RETRO_ENVIRONMENT_GET_SAVE_DIRECTORY:
            *static_cast<const char **>(data) = self->save_dir_.constData();
            return true;
        case RETRO_ENVIRONMENT_GET_LOG_INTERFACE:
            static_cast<retro_log_callback *>(data)->log = &log_cb;
            return true;
        case RETRO_ENVIRONMENT_GET_VARIABLE_UPDATE:
            *static_cast<bool *>(data) = false;
            return true;
        case RETRO_ENVIRONMENT_GET_INPUT_BITMASKS:
            return true;
        default:
            return false;
    }
}

void LibretroCore::video_cb(const void *data, unsigned width, unsigned height, size_t pitch)
{
    LibretroCore *self = instance_;
    if (data == nullptr || self == nullptr)
        return;  // duped frame: keep showing the last one

    QImage::Format format = QImage::Format_RGB555;
    if (self->pixel_format_ == RETRO_PIXEL_FORMAT_XRGB8888)
        format = QImage::Format_RGB32;
    else if (self->pixel_format_ == RETRO_PIXEL_FORMAT_RGB565)
        format = QImage::Format_RGB16;
    // The core reuses its buffer: copy before handing it to the GUI thread.
    QImage frame = QImage(static_cast<const uchar *>(data), width, height, pitch, format).copy();
    emit self->frame_ready(frame, self->aspect_);
}

void LibretroCore::audio_sample_cb(int16_t left, int16_t right)
{
    if (instance_ == nullptr)
        return;
    const int16_t frame[2] = {left, right};
    instance_->audio_buffer_.append(reinterpret_cast<const char *>(frame), sizeof(frame));
}

size_t LibretroCore::audio_batch_cb(const int16_t *data, size_t frames)
{
    if (instance_ != nullptr)
        instance_->audio_buffer_.append(reinterpret_cast<const char *>(data), frames * 2 * sizeof(int16_t));
    return frames;
}

void LibretroCore::input_poll_cb() {}

int16_t LibretroCore::input_state_cb(unsigned port, unsigned device, unsigned, unsigned id)
{
    if (instance_ == nullptr || port != 0 || device != RETRO_DEVICE_JOYPAD)
        return 0;
    const uint16_t buttons = instance_->input_->buttons();
    if (id == RETRO_DEVICE_ID_JOYPAD_MASK)
        return static_cast<int16_t>(buttons);
    return id < 16 ? ((buttons >> id) & 1) : 0;
}

/////////////////////////////////////////////////////////////////////////////
// SnesWidget

SnesWidget::SnesWidget(QWidget *parent)
    : QWidget(parent)
    , input_(new GamepadInput(this))
    , core_(new LibretroCore(input_))
{
    this->setAttribute(Qt::WA_OpaquePaintEvent);
    this->pad_name_ = this->input_->device_name();

    this->core_->moveToThread(&this->thread_);
    connect(this->core_, &LibretroCore::frame_ready, this, [this](QImage frame, double aspect) {
        this->frame_ = frame;
        this->aspect_ = aspect;
        this->update();
    });
    connect(this->core_, &LibretroCore::status, this, [this](QString message) {
        this->status_ = message;
        this->update();
    });
    connect(this->input_, &GamepadInput::device_changed, this, [this](QString name) {
        this->pad_name_ = name;
        this->update();
    });
    connect(this->input_, &GamepadInput::cycle, this, &SnesWidget::cycle_game);
    this->banner_timer_.setSingleShot(true);
    this->banner_timer_.setInterval(2500);
    connect(&this->banner_timer_, &QTimer::timeout, this, [this] {
        this->banner_.clear();
        this->update();
    });
    this->thread_.setObjectName("snes");
    this->thread_.start();
}

SnesWidget::~SnesWidget()
{
    QMetaObject::invokeMethod(this->core_, "shutdown", Qt::BlockingQueuedConnection);
    this->thread_.quit();
    this->thread_.wait();
    delete this->core_;
}

QStringList SnesWidget::list_roms()
{
    QDir dir(QDir::homePath() + "/roms/snes");
    QStringList roms;
    for (const QString &name : dir.entryList({"*.sfc", "*.smc", "*.SFC", "*.SMC"}, QDir::Files,
                                             QDir::Name | QDir::IgnoreCase))
        roms << dir.filePath(name);
    return roms;
}

QString SnesWidget::find_rom()
{
    // The last played game (remembered in the config), else the first one in ~/roms/snes.
    const QString configured = Config::get_instance()->get_snes_rom();
    if (!configured.isEmpty() && QFile::exists(configured))
        return configured;
    const QStringList roms = list_roms();
    return roms.isEmpty() ? QString() : roms.first();
}

void SnesWidget::cycle_game(int direction)
{
    if (!this->isVisible())
        return;
    const QStringList roms = list_roms();
    if (roms.isEmpty())
        return;
    const int current = roms.indexOf(find_rom());
    if (current >= 0 && roms.size() == 1)
        return;
    const int count = roms.size();
    const int next = current < 0 ? (direction > 0 ? 0 : count - 1) : (current + direction + count) % count;
    const QString rom = roms.at(next);

    Config::get_instance()->set_snes_rom(rom);  // remembered for the next start
    this->frame_ = QImage();
    this->status_.clear();
    this->banner_ = QString("%1/%2  %3").arg(next + 1).arg(count).arg(QFileInfo(rom).completeBaseName());
    this->banner_timer_.start();
    this->update();
    QMetaObject::invokeMethod(this->core_, "switch_game", Qt::QueuedConnection, Q_ARG(QString, find_core()),
                              Q_ARG(QString, rom));
}

void SnesWidget::showEvent(QShowEvent *event)
{
    QWidget::showEvent(event);
    QMetaObject::invokeMethod(this->core_, "resume", Qt::QueuedConnection, Q_ARG(QString, find_core()),
                              Q_ARG(QString, find_rom()));
}

void SnesWidget::hideEvent(QHideEvent *event)
{
    QWidget::hideEvent(event);
    QMetaObject::invokeMethod(this->core_, "pause", Qt::QueuedConnection);
}

void SnesWidget::paintEvent(QPaintEvent *)
{
    QPainter painter(this);
    painter.fillRect(this->rect(), QColor(18, 18, 18));

    QRect target = this->rect();
    if (!this->frame_.isNull()) {
        // Fit the picture at its display aspect ratio, centred, nearest-neighbour for sharp pixels.
        QSize size(target.width(), qRound(target.width() / this->aspect_));
        if (size.height() > target.height())
            size = QSize(qRound(target.height() * this->aspect_), target.height());
        target = QRect(QPoint(0, 0), size);
        target.moveCenter(this->rect().center());
        painter.drawImage(target, this->frame_);
    }

    painter.setPen(QColor(200, 200, 200));
    if (!this->banner_.isEmpty()) {
        QRect band(0, 0, this->width(), painter.fontMetrics().height() * 2);
        painter.fillRect(band, QColor(0, 0, 0, 170));
        painter.drawText(band.adjusted(8, 0, -8, 0), Qt::AlignCenter,
                         painter.fontMetrics().elidedText(this->banner_, Qt::ElideRight, band.width() - 16));
    }
    if (!this->status_.isEmpty()) {
        painter.drawText(this->rect(), Qt::AlignCenter | Qt::TextWordWrap, this->status_);
    }
    else if (this->pad_name_.isEmpty()) {
        QRect below(0, target.bottom() + 8, this->width(), this->height() - target.bottom() - 8);
        painter.drawText(below, Qt::AlignHCenter | Qt::AlignTop | Qt::TextWordWrap, "No gamepad connected");
    }
}
