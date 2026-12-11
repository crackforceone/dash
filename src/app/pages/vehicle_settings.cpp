#include <QAbstractButton>
#include <QFileInfo>
#include <QGridLayout>
#include <QJsonDocument>
#include <QJsonObject>
#include <QDebug>
#include <QPainter>
#include <QPixmap>
#include <QScrollArea>
#include <QSerialPort>
#include <QSvgRenderer>
#include <QTimer>
#include <QVBoxLayout>

#include "app/config.hpp"
#include "app/pages/vehicle_settings.hpp"
#include "app/session.hpp"

class SteeringHeaterTile : public QAbstractButton {
   public:
    SteeringHeaterTile(QWidget *parent = nullptr)
        : QAbstractButton(parent)
    {
        this->setCursor(Qt::PointingHandCursor);
        this->setFocusPolicy(Qt::NoFocus);
        this->setCheckable(false);
        this->setSizePolicy(QSizePolicy::Fixed, QSizePolicy::Fixed);
        this->setAttribute(Qt::WA_AcceptTouchEvents, true);
    }

    void set_scale(double scale)
    {
        this->scale_ = scale;
        this->updateGeometry();
        this->update();
    }

    void set_state(int stage, bool on, bool off)
    {
        this->stage_ = qBound(0, stage, 3);
        this->on_ = on;
        this->off_ = off;
        this->update();
    }

    QSize sizeHint() const override
    {
        int size = qRound(180.0 * this->scale_);
        return QSize(size, size);
    }

   protected:
    void paintEvent(QPaintEvent *) override
    {
        QPainter painter(this);
        painter.setRenderHint(QPainter::Antialiasing);

        QColor background(28, 29, 35);
        QColor border(72, 74, 84);
        QColor inactive(110, 38, 38);
        QColor active(231, 76, 60);
        QColor on_color(231, 76, 60);
        QColor off_color(52, 152, 219);

        if (this->underMouse())
            background = background.lighter(112);

        painter.setPen(QPen(border, qMax(2, qRound(this->width() * 0.02))));
        painter.setBrush(background);
        painter.drawRoundedRect(this->rect().adjusted(3, 3, -3, -3), 18, 18);

        const int box_size = qMax(8, qRound(this->width() * 0.085));
        const int box_gap = qMax(4, qRound(this->width() * 0.04));
        const int top_y = qRound(this->height() * 0.14);
        const int top_width = box_size * 3 + box_gap * 2;
        const int top_x = (this->width() - top_width) / 2;

        painter.setPen(Qt::NoPen);
        for (int idx = 0; idx < 3; ++idx) {
            QRect box(top_x + idx * (box_size + box_gap), top_y, box_size, box_size);
            painter.setBrush((this->stage_ >= idx + 1) ? active : inactive);
            painter.drawRoundedRect(box, 2, 2);
        }

        const int icon_side = qRound(this->width() * 0.52);
        QRect icon_rect((this->width() - icon_side) / 2, qRound(this->height() * 0.26), icon_side, icon_side);

        QPixmap icon(icon_rect.size());
        icon.fill(Qt::transparent);
        QPainter icon_painter(&icon);
        QSvgRenderer renderer(QStringLiteral(":/icons/heated_steering_wheel.svg"));
        renderer.render(&icon_painter, QRectF(0, 0, icon_rect.width(), icon_rect.height()));
        icon_painter.setCompositionMode(QPainter::CompositionMode_SourceIn);
        icon_painter.fillRect(icon.rect(), QColor(226, 229, 236));
        icon_painter.end();
        painter.drawPixmap(icon_rect.topLeft(), icon);

        const int bottom_size = qMax(8, qRound(this->width() * 0.075));
        QRect bottom_box((this->width() - bottom_size) / 2, qRound(this->height() * 0.87), bottom_size, bottom_size);
        painter.setPen(Qt::NoPen);
        painter.setBrush(this->on_ ? on_color : off_color);
        painter.drawRoundedRect(bottom_box, 2, 2);
    }

   private:
    double scale_ = 1.0;
    int stage_ = 0;
    bool on_ = false;
    bool off_ = true;
};

namespace {
const QString kHeaterDevicePath = QStringLiteral("/dev/tty-heater");
const int kReconnectIntervalMs = 2000;

bool parse_json_bool(const QJsonValue &value, bool default_value = false)
{
    if (value.isBool())
        return value.toBool();

    if (value.isDouble())
        return !qFuzzyIsNull(value.toDouble());

    if (value.isString()) {
        const QString normalized = value.toString().trimmed().toLower();
        if ((normalized == "1") || (normalized == "true") || (normalized == "on") || (normalized == "yes"))
            return true;
        if ((normalized == "0") || (normalized == "false") || (normalized == "off") || (normalized == "no"))
            return false;
    }

    return default_value;
}

int parse_json_int(const QJsonValue &value, int default_value = 0)
{
    if (value.isDouble())
        return value.toInt(default_value);

    if (value.isString()) {
        bool ok = false;
        const int parsed = value.toString().toInt(&ok);
        if (ok)
            return parsed;
    }

    return default_value;
}
}

VehicleSettingsPage::VehicleSettingsPage(Arbiter &arbiter, QWidget *parent)
    : QWidget(parent)
    , Page(arbiter, "Vehicle Settings", "directions_car", true, this)
    , config(Config::get_instance())
    , serial(new QSerialPort(this))
    , reconnect_timer(new QTimer(this))
    , heating_tile(nullptr)
    , tiles_host(nullptr)
{
    connect(this->serial, &QSerialPort::readyRead, this, &VehicleSettingsPage::handle_ready_read);
    connect(this->serial, &QSerialPort::errorOccurred, this, &VehicleSettingsPage::handle_serial_error);
    connect(this->reconnect_timer, &QTimer::timeout, this, &VehicleSettingsPage::try_reconnect);
    connect(this->config, &Config::vehicle_tile_scale_changed, this, &VehicleSettingsPage::update_tile_scale);
}

void VehicleSettingsPage::init()
{
    auto *layout = new QVBoxLayout(this);
    layout->setContentsMargins(12, 12, 12, 12);
    layout->setSpacing(12);

    this->tiles_host = new QWidget(this);
    auto *tiles_layout = new QGridLayout(this->tiles_host);
    tiles_layout->setContentsMargins(0, 0, 0, 0);
    tiles_layout->setSpacing(12);
    tiles_layout->setAlignment(Qt::AlignTop | Qt::AlignLeft);

    this->heating_tile = new SteeringHeaterTile(this->tiles_host);
    connect(this->heating_tile, &QAbstractButton::clicked, this, [this](bool) {
        this->send_command("TRIGGER");
    });
    tiles_layout->addWidget(this->heating_tile, 0, 0, Qt::AlignTop | Qt::AlignLeft);

    auto *scroll_area = new QScrollArea(this);
    Session::Forge::to_touch_scroller(scroll_area);
    scroll_area->setWidgetResizable(true);
    scroll_area->setWidget(this->tiles_host);

    layout->addWidget(scroll_area, 1);

    this->update_tile_scale();
    this->reconnect_timer->start(kReconnectIntervalMs);
    this->try_reconnect();
}

void VehicleSettingsPage::try_reconnect()
{
    if (this->serial->isOpen())
        return;

    if (!QFileInfo::exists(kHeaterDevicePath))
        return;

    this->read_buffer.clear();
    this->serial->setPortName(kHeaterDevicePath);
    this->serial->setBaudRate(QSerialPort::Baud115200);
    this->serial->setDataBits(QSerialPort::Data8);
    this->serial->setParity(QSerialPort::NoParity);
    this->serial->setStopBits(QSerialPort::OneStop);
    this->serial->setFlowControl(QSerialPort::NoFlowControl);

    if (this->serial->open(QIODevice::ReadWrite)) {
        qDebug() << "[VehicleSettingsPage] Connected to" << kHeaterDevicePath;
        this->send_command("STATUS");
    }
    else {
        qWarning() << "[VehicleSettingsPage] Failed to open" << kHeaterDevicePath << ":" << this->serial->errorString();
    }
}

void VehicleSettingsPage::send_command(QString command)
{
    if (!this->serial->isOpen())
        return;

    this->serial->write((command + "\n").toUtf8());
    this->serial->flush();
}

void VehicleSettingsPage::handle_ready_read()
{
    this->read_buffer.append(this->serial->readAll());

    int newline_index = -1;
    while ((newline_index = this->read_buffer.indexOf('\n')) != -1) {
        QByteArray line = this->read_buffer.left(newline_index).trimmed();
        this->read_buffer.remove(0, newline_index + 1);

        if (line.isEmpty())
            continue;

        QJsonParseError error;
        QJsonDocument document = QJsonDocument::fromJson(line, &error);
        if (error.error != QJsonParseError::NoError || !document.isObject())
            continue;

        QJsonObject object = document.object();
        QString type = object.value("type").toString();
        if (type == "state") {
            const QJsonObject raw = object.value("raw").toObject();

            const int stage = parse_json_int(object.value("stage"), parse_json_int(raw.value("stage"), 0));
            const bool on = parse_json_bool(object.value("on"), parse_json_bool(raw.value("on"), stage > 0));
            const bool off = parse_json_bool(object.value("off"), parse_json_bool(raw.value("off"), !on));

            this->apply_state(stage, on, off);
        }
        else if (type == "boot") {
            qDebug().noquote() << "[VehicleSettingsPage]" << object.value("msg").toString();
        }
        else if (type == "error") {
            qWarning().noquote() << "[VehicleSettingsPage]" << object.value("msg").toString();
        }
    }
}

void VehicleSettingsPage::handle_serial_error(QSerialPort::SerialPortError error)
{
    if (error == QSerialPort::NoError)
        return;

    qWarning() << "[VehicleSettingsPage] Serial error:" << this->serial->errorString();

    if (this->serial->isOpen())
        this->serial->close();
}

void VehicleSettingsPage::apply_state(int stage, bool on, bool off)
{
    if (this->heating_tile != nullptr)
        this->heating_tile->set_state(stage, on, off);
}

void VehicleSettingsPage::update_tile_scale()
{
    if (this->heating_tile != nullptr)
        this->heating_tile->set_scale(this->config->get_vehicle_tile_scale());
}

