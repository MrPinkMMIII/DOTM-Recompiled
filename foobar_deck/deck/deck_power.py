"""Optional Steam launch wrapper: python3 "/path/to/deck_power.py" %command%.

Writes timestamped battery discharge readings alongside the game's logs.
Remove the wrapper from the Steam launch options after the measurement.
"""
import csv
import os
import signal
import subprocess
import sys
import time
from datetime import datetime
from pathlib import Path


def system_battery(root):
    for path in sorted(root.glob("BAT*")):
        try:
            if (path / "type").read_text().strip() != "Battery":
                continue
            scope = path / "scope"
            if scope.exists() and scope.read_text().strip() == "Device":
                continue
            if (path / "uevent").is_file():
                return path
        except OSError:
            continue
    return None


def reading(path):
    try:
        fields = dict(line.split("=", 1) for line in (path / "uevent").read_text().splitlines() if "=" in line)
        status = fields.get("POWER_SUPPLY_STATUS", "Unknown")
        if status != "Discharging":
            return status, "", ""
        if "POWER_SUPPLY_POWER_NOW" in fields:
            watts = abs(int(fields["POWER_SUPPLY_POWER_NOW"])) / 1e6
            source = "power_now"
        else:
            voltage = int(fields["POWER_SUPPLY_VOLTAGE_NOW"])
            watts = abs(int(fields["POWER_SUPPLY_CURRENT_NOW"])) * voltage / 1e12
            source = "current_now*voltage_now"
        return (status, round(watts, 3), source) if watts > 0 else (status, "", "")
    except (OSError, KeyError, ValueError):
        return "Unavailable", "", ""


def record(stream, battery, process, interval=5):
    writer = csv.writer(stream)
    writer.writerow(["local_time", "elapsed_s", "battery_status", "battery_w", "source"])
    start = time.monotonic()
    while process.poll() is None:
        writer.writerow([datetime.now().astimezone().isoformat(timespec="seconds"),
                         round(time.monotonic() - start, 2), *reading(battery)])
        stream.flush()
        try:
            process.wait(timeout=interval)
        except subprocess.TimeoutExpired:
            pass


def main(command):
    if not command:
        sys.exit(__doc__)
    logs = Path(__file__).resolve().parent / "logs"
    battery = system_battery(Path("/sys/class/power_supply"))
    if battery is None:
        print("TF3: system battery unavailable", file=sys.stderr, flush=True)
        os.execvp(command[0], command)
    process = subprocess.Popen(command)
    if sys.platform == "linux":
        def forward(signum, _frame):
            process.send_signal(signum)
        signal.signal(signal.SIGTERM, forward)
        signal.signal(signal.SIGHUP, forward)
    try:
        logs.mkdir(exist_ok=True)
        stamp = datetime.now().strftime("%Y%m%d-%H%M%S-%f")
        with (logs / f"battery-{stamp}.csv").open("x", newline="", encoding="utf-8") as stream:
            record(stream, battery, process)
    except OSError as error:
        print(f"TF3: battery log unavailable: {error}", file=sys.stderr, flush=True)
    return process.wait()


if __name__ == "__main__":
    sys.exit(main(sys.argv[1:]))
