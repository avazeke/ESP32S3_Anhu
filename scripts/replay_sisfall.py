"""[Co] 回放指定人员的全部试次。输入为含 SAxx/SExx 目录的 SisFall 原始 zip。"""
import argparse
import csv
import re
import statistics
import subprocess
import tempfile
import zipfile
from pathlib import Path

parser = argparse.ArgumentParser()
parser.add_argument("archive", type=Path)
parser.add_argument("subjects", nargs="+")
parser.add_argument("--exe", type=Path, default=Path("build/sisfall_trial.exe"))
args = parser.parse_args()
subjects = set(args.subjects)
found = set()
with zipfile.ZipFile(args.archive) as archive, tempfile.TemporaryFile() as trials:
    for path in sorted(archive.namelist()):
        name = path.split("/")[-1]
        match = re.fullmatch(r"[DF]\d{2}_(S[AE]\d{2})_R\d{2}\.txt", name)
        if match and match[1] in subjects:
            found.add(match[1])
            trials.write(b"@" + name.encode("ascii") + b"\n")
            trials.write(archive.read(path) + b"\n")
    if subjects != found:
        parser.error(f"Missing subjects: {subjects-found}")
    trials.seek(0)
    result = subprocess.run([args.exe.resolve()], stdin=trials, stdout=subprocess.PIPE,
                            text=True, check=True)
falls = missed = false_alerts = daily_rows = 0
delay = []
for name, rows, alerts, delay_ms in csv.reader(result.stdout.splitlines()):
    if int(rows) < 4:
        raise ValueError(f"Empty trial {name}")
    if name.startswith("F"):
        falls += 1
        missed += int(alerts) == 0
        if int(alerts):
            delay.append(int(delay_ms))
    else:
        false_alerts += int(alerts)
        daily_rows += int(rows)
hours = daily_rows / 200 / 3600
print(f"subjects={sorted(found)} falls={falls} missed={missed} ADL_hours={hours:.4f} false_alerts={false_alerts}")
if hours:
    print(f"false_alerts_per_ADL_hour={false_alerts/hours:.3f}")
if delay:
    print(f"candidate_to_alert_ms median={statistics.median(delay)} range={min(delay)}..{max(delay)}")
