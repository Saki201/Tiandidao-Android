"""仅本机编译真实双触点 app_process 工具，缓存和产物位于项目内。"""

import hashlib
import json
import os
from pathlib import Path
import subprocess
import sys
import zipfile

ROOT = Path(__file__).resolve().parent
BUILD = ROOT / "build"
SDK = Path(r"C:\Program Files (x86)\Android\android-sdk")
JDK = Path(r"D:\jdk")


def main():
    sys.stdout.reconfigure(encoding="utf-8")
    for name in ["classes", "dex", "tmp"]:
        (BUILD / name).mkdir(parents=True, exist_ok=True)
    android = SDK / "platforms/android-35/android.jar"
    d8 = SDK / "build-tools/35.0.0/lib/d8.jar"
    environment = os.environ.copy()
    environment.update(TEMP=str(BUILD / "tmp"), TMP=str(BUILD / "tmp"), JAVA_HOME=str(JDK))

    def run(command):
        print("运行", Path(command[0]).name, flush=True)
        subprocess.run([str(argument) for argument in command], check=True,
                       cwd=ROOT, env=environment)

    source = ROOT / "src/org/tiandidao/diagnostics/MultiTouchProbe.java"
    run([JDK / "bin/javac.exe", "-encoding", "UTF-8", "-source", "8", "-target", "8",
         "-bootclasspath", android, "-d", BUILD / "classes", source])
    classes = BUILD / "compiled-classes.jar"
    with zipfile.ZipFile(classes, "w") as archive:
        for path in sorted((BUILD / "classes").rglob("*.class")):
            archive.write(path, path.relative_to(BUILD / "classes").as_posix())
    run([JDK / "bin/java.exe", "-Djava.io.tmpdir=" + str(BUILD / "tmp"), "-cp", d8,
         "com.android.tools.r8.D8", "--min-api", "30", "--lib", android,
         "--output", BUILD / "dex", classes])
    output = BUILD / "tiandidao-multitouch.jar"
    with zipfile.ZipFile(output, "w", zipfile.ZIP_DEFLATED) as archive:
        archive.write(BUILD / "dex/classes.dex", "classes.dex")
    report = {"artifact": str(output), "sha256": hashlib.sha256(output.read_bytes()).hexdigest(),
              "main_class": "org.tiandidao.diagnostics.MultiTouchProbe", "min_api": 30,
              "built_on_host_only": True}
    (BUILD / "build-report.json").write_text(json.dumps(report, ensure_ascii=False, indent=2) + "\n", encoding="utf-8")
    print(json.dumps(report, ensure_ascii=False, indent=2))


if __name__ == "__main__":
    main()
