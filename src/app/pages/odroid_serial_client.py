#!/usr/bin/env python3
"""
Odroid M1 <-> ESP32-C3 serial client.

Reads JSON state lines from the ESP32-C3 (LED monitor + switch trigger)
and lets you send commands (STATUS, TRIGGER, TRIGGER:<ms>, STREAM:ON/OFF).

Usage:
    python3 odroid_serial_client.py [--port /dev/ttyACM0] [--baud 115200]

Requires: pyserial  (pip install pyserial)
"""

import argparse
import json
import sys
import threading
import time


def load_serial_backend():
    """Load pyserial and return (Serial, SerialException) or (None, None)."""
    try:
        import serial as serial_mod
    except Exception:
        return None, None

    serial_cls = getattr(serial_mod, "Serial", None)
    serial_exc = getattr(serial_mod, "SerialException", Exception)
    if serial_cls is None:
        return None, None

    return serial_cls, serial_exc


def emit(machine: bool, payload: dict):
    if machine:
        print(json.dumps(payload), flush=True)
    else:
        msg_type = payload.get("type")
        if msg_type == "state":
            stage = payload.get("stage", 0)
            off = payload.get("off")
            on = payload.get("on")
            raw = payload.get("raw", {})
            print(
                f"[state] device_off={bool(off)} device_on={bool(on)} "
                f"heating_stage={stage} raw={raw}"
            )
        elif msg_type == "event":
            print(f"[event] {payload.get('event')} ms={payload.get('ms')}")
        elif msg_type == "boot":
            print(f"[boot] {payload.get('msg')}")
        elif msg_type == "ack":
            print(f"[ack] {payload.get('cmd')}")
        elif msg_type == "error":
            print(f"[error] {payload.get('msg')} (cmd={payload.get('cmd')})")
        else:
            print(f"[unknown] {payload}")


def reader_thread(ser, stop_event: threading.Event, machine: bool, serial_exception):
    """Continuously read lines from the ESP32 and print parsed state."""
    while not stop_event.is_set():
        try:
            line = ser.readline().decode("utf-8", errors="replace").strip()
        except serial_exception:
            emit(machine, {"type": "error", "msg": "connection lost"})
            stop_event.set()
            break

        if not line:
            continue

        try:
            data = json.loads(line)
        except json.JSONDecodeError:
            print(f"[raw] {line}")
            continue

        msg_type = data.get("type")

        if msg_type == "state":
            emit(machine, data)

        elif msg_type == "event":
            emit(machine, data)

        elif msg_type == "boot":
            emit(machine, data)

        elif msg_type == "ack":
            emit(machine, data)

        elif msg_type == "error":
            emit(machine, data)

        else:
            emit(machine, {"type": "unknown", "data": data})


def main():
    parser = argparse.ArgumentParser(description="ESP32-C3 LED monitor / switch client")
    parser.add_argument("--port", default="/dev/tty-heater", help="Serial port (default: /dev/tty-heater)")
    parser.add_argument("--baud", type=int, default=115200, help="Baud rate (default: 115200)")
    parser.add_argument("--machine", action="store_true", help="Emit JSON lines for UI consumption")
    args = parser.parse_args()

    serial_cls, serial_exception = load_serial_backend()
    if serial_cls is None:
        message = (
            "pyserial not available (or wrong 'serial' package installed). "
            "Run: python3 -m pip uninstall -y serial && python3 -m pip install pyserial"
        )
        emit(args.machine, {"type": "error", "msg": message})
        if not args.machine:
            print(message)
        sys.exit(1)

    try:
        ser = serial_cls(args.port, args.baud, timeout=1)
    except serial_exception as e:
        print(f"Failed to open {args.port}: {e}")
        print("Tip: run 'ls /dev/ttyACM*' or 'ls /dev/ttyUSB*' to find the right port,")
        print("and make sure your user is in the 'dialout' group (or run with sudo).")
        sys.exit(1)

    time.sleep(2)  # allow board to finish reset after opening the port

    stop_event = threading.Event()
    t = threading.Thread(target=reader_thread, args=(ser, stop_event, args.machine, serial_exception), daemon=True)
    t.start()

    emit(args.machine, {"type": "boot", "msg": f"Connected to {args.port} @ {args.baud}"})
    if not args.machine:
        print("Type commands, or 'quit' to exit.")
        print("Commands: STATUS | TRIGGER | TRIGGER:<ms> | STREAM:ON | STREAM:OFF")

    try:
        while not stop_event.is_set():
            try:
                cmd = input("> ").strip()
            except EOFError:
                break

            if cmd.lower() in ("quit", "exit"):
                break
            if not cmd:
                continue

            ser.write((cmd + "\n").encode("utf-8"))
    except KeyboardInterrupt:
        pass
    finally:
        stop_event.set()
        ser.close()
        print("\nDisconnected.")


if __name__ == "__main__":
    main()