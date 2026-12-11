#pragma once

#include <QtWidgets>
#include <QSerialPort>

#include "app/pages/page.hpp"

class Arbiter;
class Config;
class SteeringHeaterTile;
class QTimer;

class VehicleSettingsPage : public QWidget, public Page {
    Q_OBJECT

   public:
    VehicleSettingsPage(Arbiter &arbiter, QWidget *parent = nullptr);

    void init() override;

   private:
    void try_reconnect();
    void send_command(QString command);
    void handle_ready_read();
    void handle_serial_error(QSerialPort::SerialPortError error);
    void apply_state(int stage, bool on, bool off);
    void update_tile_scale();

    Config *config;
    QSerialPort *serial;
    QTimer *reconnect_timer;
    QByteArray read_buffer;
    SteeringHeaterTile *heating_tile;
    QWidget *tiles_host;
};
