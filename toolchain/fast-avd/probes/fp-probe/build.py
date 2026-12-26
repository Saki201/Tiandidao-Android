"""构建独立 ARM 浮点桥接诊断包，全部缓存保留在当前目录。"""

import argparse
import hashlib
import os
from pathlib import Path
import subprocess
import sys
import zipfile

ROOT = Path(__file__).resolve().parent
SDK = Path(r"C:\Program Files (x86)\Android\android-sdk")
NDK = Path(r"C:\Program Files (x86)\Android\AndroidNDK\android-ndk-r23c")
JDK = Path(r"D:\jdk")
TOOLS = SDK / "build-tools/35.0.0"


def main():
    sys.stdout.reconfigure(encoding="utf-8")
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("--fixed-fp-source", type=Path)
    options = parser.parse_args()
    build = ROOT / ("build-fixed" if options.fixed_fp_source else "build")
    for name in ["classes", "dex", "tmp", "native"]:
        (build / name).mkdir(parents=True, exist_ok=True)
    environment = os.environ.copy()
    environment.update(TEMP=str(build / "tmp"), TMP=str(build / "tmp"), JAVA_HOME=str(JDK))

    def run(command):
        command = [str(argument) for argument in command]
        print("运行", Path(command[0]).name, flush=True)
        subprocess.run(command, check=True, env=environment, cwd=ROOT)

    android = SDK / "platforms/android-35/android.jar"
    compiler = NDK / "toolchains/llvm/prebuilt/windows-x86_64/bin/clang++.exe"
    library = build / "native/libbridgeprobe.so"
    fixed_arguments = []
    if options.fixed_fp_source:
        if not options.fixed_fp_source.is_file():
            raise SystemExit("修复源码尚未就绪 " + str(options.fixed_fp_source))
        fixed_arguments = [options.fixed_fp_source, "-Wl,--wrap=__fe_raise_inexact"]
    run([compiler, "--target=armv7a-linux-androideabi21", "-std=c++17", "-fPIC", "-shared", "-O1", "-g",
         "-static-libstdc++", "-Wl,-z,max-page-size=16384", "-Wl,-soname,libbridgeprobe.so",
         ROOT / "native/probe.cpp", ROOT / "native/vdiv.S", *fixed_arguments, "-llog", "-lm", "-o", library])
    run([JDK / "bin/javac.exe", "-encoding", "UTF-8", "-source", "8", "-target", "8", "-bootclasspath", android,
         "-d", build / "classes", *sorted((ROOT / "java").rglob("*.java"))])
    classes = build / "classes.jar"
    with zipfile.ZipFile(classes, "w") as archive:
        for path in sorted((build / "classes").rglob("*.class")):
            archive.write(path, path.relative_to(build / "classes").as_posix())
    run([JDK / "bin/java.exe", "-Djava.io.tmpdir=" + str(build / "tmp"), "-cp", TOOLS / "lib/d8.jar",
         "com.android.tools.r8.D8", "--min-api", "21", "--lib", android, "--output", build / "dex", classes])
    unsigned = build / "unsigned.apk"
    run([TOOLS / "aapt.exe", "package", "-f", "-M", ROOT / "AndroidManifest.xml", "-I", android, "-F", unsigned])
    with zipfile.ZipFile(unsigned, "a", zipfile.ZIP_STORED) as archive:
        archive.write(build / "dex/classes.dex", "classes.dex")
        archive.write(library, "lib/armeabi-v7a/libbridgeprobe.so")
    aligned = build / "aligned.apk"
    run([TOOLS / "zipalign.exe", "-f", "-P", "16", "4", unsigned, aligned])
    key = ROOT / "build/probe-key.p12"
    if not key.exists():
        run([JDK / "bin/keytool.exe", "-genkeypair", "-keystore", key, "-storepass", "android", "-keypass", "android",
             "-alias", "probe", "-dname", "CN=ARM bridge probe", "-keyalg", "RSA", "-keysize", "2048", "-validity", "3650"])
    apk = build / "arm-fp-probe.apk"
    run([JDK / "bin/java.exe", "-jar", TOOLS / "lib/apksigner.jar", "sign", "--ks", key,
         "--ks-pass", "pass:android", "--out", apk, aligned])
    run([JDK / "bin/java.exe", "-jar", TOOLS / "lib/apksigner.jar", "verify", "--verbose", apk])
    print("APK", apk)
    print("SHA256", hashlib.sha256(apk.read_bytes()).hexdigest())


if __name__ == "__main__":
    main()
