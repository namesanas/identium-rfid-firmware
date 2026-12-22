"""Flash the WiFi firmware onto the custom board's ESP32-C3 using esptool v5."""

import argparse
import importlib.util
import json
import os
from pathlib import Path
import struct
import subprocess
import sys


ROOT = Path(__file__).resolve().parents[1]
BUILD_DIR = ROOT / "build_esp32c3"
IMAGE = BUILD_DIR / "wifi_coprocessor_esp32c3_merged.bin"
APP = BUILD_DIR / "wifi_coprocessor.bin"
APP_OFFSET = 0x10000
ESP32C3_CHIP_ID = 5
DEFAULT_PORT = "COM14"
LIST_PORTS = ("import json; from serial.tools import list_ports; "
              "print(json.dumps([[p.device, p.description] for p in list_ports.comports()]))")
STEPS = """\
CN11: pin 3 to adapter GND, pin 4 to adapter RX, pin 5 to adapter TX. Adapter VCC not connected.
1. Unplug the board's power and fit J2.
2. Hold RST (KEY1), then plug the power back in.
3. Keep holding RST until this tool says it is finished.
Close any serial monitor using the adapter's port."""
RETRY = """\
Flash failed. Unplug the board's power, check that J2 is fitted, hold RST, plug the
power back in and run this tool again while still holding RST. If it still cannot
connect, check that CN11 pin 4 goes to the adapter's RX and pin 5 to its TX."""


def esptool_python(override=None):
    candidates = []
    if override:
        candidates.append(Path(override))
    else:
        if importlib.util.find_spec("esptool") is not None:
            candidates.append(Path(sys.executable))
        env_path = os.environ.get("IDF_PYTHON_ENV_PATH")
        if env_path:
            candidates.append(Path(env_path) / "Scripts" / "python.exe")
        candidates.extend(
            sorted(Path("C:/Espressif/tools/python").glob("*/venv/Scripts/python.exe"),
                   reverse=True)
        )
    for candidate in candidates:
        if not candidate.is_file():
            continue
        result = subprocess.run(
            [str(candidate), "-c", "import esptool; print(esptool.__version__)"],
            capture_output=True, text=True,
        )
        if result.returncode == 0 and result.stdout.strip().startswith("5."):
            return str(candidate)
    raise ValueError("esptool v5 not found. Use --python PATH to its Python interpreter.")


def connected_ports(python):
    """[(port, description)] by COM number. esptool's Python always has pyserial;
    the Python running this script may not."""
    result = subprocess.run([python, "-c", LIST_PORTS], capture_output=True, text=True)
    if result.returncode:
        raise ValueError("Could not list the COM ports. Use --port COMx instead.")
    ports = [(device, description) for device, description in json.loads(result.stdout)]
    return sorted(ports, key=lambda port: (len(port[0]), port[0]))


def choose_port(python):
    """Ask for a connected COM port; None means exit."""
    while True:
        ports = connected_ports(python)
        names = [device.upper() for device, _ in ports]
        print()
        if not ports:
            print("No COM ports found. Connect the USB-to-serial adapter.")
            if input("Press Enter to look again, or 0 to exit: ").strip() == "0":
                return None
            continue
        print("Connected COM ports:")
        for device, description in ports:
            print(f"  {device:<7}{description}")
        default = DEFAULT_PORT if DEFAULT_PORT in names else names[0] if len(names) == 1 else ""
        hint = f"Enter for {default}, " if default else ""
        answer = input(f"COM number, for example {names[0].removeprefix('COM')} "
                       f"({hint}R to look again, 0 to exit): ").strip().upper()
        if answer == "0":
            return None
        if answer == "R":
            continue
        name = default if not answer else f"COM{answer}" if answer.isdecimal() else answer
        if name in names:
            return name
        print(f"{name} is not connected." if name else "Choose one of the listed ports.")


def checked_image():
    """Version of the merged image; raises ValueError if it must not be flashed."""
    if not IMAGE.is_file():
        raise ValueError(f"Firmware image not found: {IMAGE}")
    data = IMAGE.read_bytes()
    app = data[APP_OFFSET:]
    for part in (data, app):      # bootloader, then application
        if len(part) < 0x90 or part[0] != 0xE9 or struct.unpack_from("<H", part, 12)[0] != ESP32C3_CHIP_ID:
            raise ValueError(f"Not a complete ESP32-C3 image: {IMAGE.name}")
    if struct.unpack_from("<I", app, 0x20)[0] != 0xABCD5432:
        raise ValueError("ESP-IDF application descriptor is missing.")
    project = app[0x50:0x70].split(b"\0", 1)[0].decode()
    if project != "wifi_coprocessor":
        raise ValueError(f"Unexpected application: {project}")
    if APP.is_file() and not app.startswith(APP.read_bytes()):
        raise ValueError("The firmware was rebuilt after this image was made. Run merge-bin again\n"
                         "(see FIRMWARE_SWITCHING.md), then retry.")
    return app[0x30:0x50].split(b"\0", 1)[0].decode()


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("--port", help="COM port; asked for when left out")
    parser.add_argument("--baud", type=int, default=115200)
    parser.add_argument("--python", help="Python interpreter containing esptool v5")
    parser.add_argument("--dry-run", action="store_true", help="Check the image without opening a port")
    args = parser.parse_args()

    try:
        version = checked_image()
        python = esptool_python(args.python)
        print(f"ESP32-C3 WiFi firmware {version}\n\n{STEPS}", flush=True)
        port = args.port or choose_port(python)
        if port is None:
            return 0
        command = [
            python, "-m", "esptool", "--chip", "esp32c3", "--port", port,
            "--baud", str(args.baud), "--before", "no-reset", "--after", "no-reset",
            "write-flash", "0x0", str(IMAGE),
        ]
        if args.dry_run:
            print(subprocess.list2cmdline(command))
            return 0
        print(f"\nFlashing {port}. Keep holding RST.", flush=True)
        result = subprocess.run(command)
        if result.returncode:
            print("\n" + RETRY, file=sys.stderr)
            return result.returncode
        print("\nFinished and verified. Unplug the board's power, remove J2, release RST,\n"
              "then plug the power back in.")
        return 0
    except (OSError, ValueError, struct.error) as error:
        print(f"Error: {error}", file=sys.stderr)
        return 1
    except (EOFError, KeyboardInterrupt):
        print("\nCancelled.", file=sys.stderr)
        return 1


if __name__ == "__main__":
    sys.exit(main())
