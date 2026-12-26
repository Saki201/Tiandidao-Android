"""构建《天地道》ARMv7 兼容性探测 APK，所有缓存保存在工程目录。"""
import argparse
import hashlib
import json
import os
from pathlib import Path
import shutil
import subprocess
import sys
import zipfile

sys.stdout.reconfigure(encoding="utf-8")
sys.stderr.reconfigure(encoding="utf-8")


ROOT = Path(__file__).resolve().parent
BUILD = ROOT / "build"
WORKSPACE = ROOT.parent


def arguments():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("--sdk", type=Path, default=os.environ.get("ANDROID_SDK_ROOT"))
    parser.add_argument("--ndk", type=Path, default=os.environ.get("ANDROID_NDK_HOME"))
    parser.add_argument("--jdk", type=Path, default=os.environ.get("JAVA_HOME"))
    parser.add_argument("--build-tools", help="指定 SDK build-tools 目录中的版本")
    parser.add_argument("--platform", default="android-35")
    parser.add_argument("--resources", type=Path, default=WORKSPACE / "extracted/sis/system/apps/HellStrikerII/res.spk")
    parser.add_argument("--engine", type=Path, default=ROOT.parent.parent / "7Days-AN/Hebdomad-android/assets/engine.arm")
    parser.add_argument("--e32-engine", type=Path, default=WORKSPACE / "analysis/e32/HellStrikerII.uncompressed.exe")
    parser.add_argument("--world-sampling-experiment", action="store_true",
                        help="测试高分辨率精细透视和双线性地图采样")
    return parser.parse_args()


def sha256(path):
    with path.open("rb") as stream:
        return hashlib.file_digest(stream, "sha256").hexdigest()


def main():
    options = arguments()
    for name in ("sdk", "ndk", "jdk"):
        value = getattr(options, name)
        if value is None or not value.is_dir():
            raise SystemExit(f"请通过 --{name} 或对应环境变量指定现有工具链目录")
    sdk, ndk, jdk = options.sdk.resolve(), options.ndk.resolve(), options.jdk.resolve()
    if options.build_tools:
        tools = sdk / "build-tools" / options.build_tools
    else:
        versions = sorted((path for path in (sdk / "build-tools").iterdir() if path.is_dir()), key=lambda p: tuple(int(n) for n in p.name.split(".") if n.isdigit()))
        if not versions:
            raise SystemExit("SDK 中没有 build-tools")
        tools = versions[-1]
    android = sdk / "platforms" / options.platform / "android.jar"
    compiler = ndk / "toolchains/llvm/prebuilt/windows-x86_64/bin/clang++.exe"
    required = [android, compiler, jdk / "bin/javac.exe", tools / "aapt.exe", tools / "zipalign.exe", tools / "lib/d8.jar", tools / "lib/apksigner.jar"]
    for path in required:
        if not path.is_file():
            raise SystemExit(f"缺少构建工具 {path}")
    for name in ("classes", "dex", "aar", "native", "tmp"):
        (BUILD / name).mkdir(parents=True, exist_ok=True)
    environment = os.environ.copy()
    environment.update(TEMP=str(BUILD / "tmp"), TMP=str(BUILD / "tmp"), JAVA_HOME=str(jdk), PYTHONIOENCODING="utf-8")

    def run(command):
        print("运行", Path(command[0]).name, flush=True)
        subprocess.run([str(item) for item in command], check=True, cwd=ROOT, env=environment)

    # 每次构建都从实际打包文件生成清单，转换后的资源包可用 --resources 指定。
    assets = ROOT / "assets"
    assets.mkdir(exist_ok=True)
    records = []
    original_data = WORKSPACE / "extracted/sis/system/apps/HellStrikerII"
    inputs = ((options.resources, "res.spk", False), (options.engine, "engine.arm", False),
              (options.e32_engine, "engine.e32", False), (original_data / "config.sdt", "config.sdt", True),
              (original_data / "HellStrikerII.bin", "HellStrikerII.bin", True))
    for source, name, preserve in inputs:
        if not source.is_file():
            raise SystemExit(f"游戏输入文件不存在 {source}")
        destination = assets / name
        if source.resolve() != destination.resolve() and (not destination.exists() or sha256(source) != sha256(destination)):
            shutil.copy2(source, destination)
        records.append({"name": name, "length": destination.stat().st_size, "sha256": sha256(destination), "preserve": preserve})
    (assets / "game-files.json").write_text(json.dumps({"format": 1, "files": records}, ensure_ascii=False, indent=2) + "\n", encoding="utf-8")
    run([sys.executable, ROOT / "prepare_shaders.py"])
    with zipfile.ZipFile(ROOT / "third_party/SDL3-3.4.20.aar") as archive:
        archive.extractall(BUILD / "aar")
    sdl = BUILD / "aar/prefab/modules/SDL3-shared/libs/android.armeabi-v7a/libSDL3.so"
    libraries = ROOT / "libs/armeabi-v7a"
    libraries.mkdir(parents=True, exist_ok=True)
    shutil.copy2(sdl, libraries / "libSDL3.so")
    native_flags = [compiler, "--target=armv7a-linux-androideabi21", "-std=c++17", "-fPIC", "-g",
                    "-I", ROOT / "third_party/SDL-include"]
    native_sources = sorted((ROOT / "native").glob("*.cpp"))
    if options.world_sampling_experiment:
        # 只优化采样热循环，沿用已验证的 E32 桥接编译配置。
        native_flags.append("-DTIANDIDAO_E32_WORLD_SAMPLING_EXPERIMENT=1")
        sampling_source = ROOT / "native/e32_world_sampling.cpp"
        sampling_object = BUILD / "native/e32_world_sampling.o"
        run([*native_flags, "-O2", "-c", sampling_source, "-o", sampling_object])
        native_sources[native_sources.index(sampling_source)] = sampling_object
    # native 通配源包含 e32_fp_mode.cpp，包装 NDK r23c 的 IXC 累计异常实现。
    native_command = [*native_flags, "-shared", "-O1",
         "-static-libstdc++", "-Wl,-z,max-page-size=16384", "-Wl,-soname,libmain.so",
         "-Wl,--wrap=__fe_raise_inexact",
         *native_sources,
         "-L", libraries, "-lSDL3", "-ldl", "-llog", "-landroid", "-lGLESv2", "-lm", "-latomic", "-o", libraries / "libmain.so"]
    run(native_command)
    sources = sorted((ROOT / "java").rglob("*.java"))
    for stale in (BUILD / "classes").rglob("*.class"):
        stale.unlink()
    run([jdk / "bin/javac.exe", "-encoding", "UTF-8", "-source", "8", "-target", "8", "-bootclasspath", android,
         "-classpath", BUILD / "aar/classes.jar", "-d", BUILD / "classes", *sources])
    classes = BUILD / "app-classes.jar"
    with zipfile.ZipFile(classes, "w") as archive:
        for path in sorted((BUILD / "classes").rglob("*.class")):
            archive.write(path, path.relative_to(BUILD / "classes").as_posix())
    run([jdk / "bin/java.exe", "-Djava.io.tmpdir=" + str(BUILD / "tmp"), "-cp", tools / "lib/d8.jar",
         "com.android.tools.r8.D8", "--min-api", "21", "--lib", android, "--output", BUILD / "dex", classes, BUILD / "aar/classes.jar"])
    unsigned = BUILD / "unsigned.apk"
    run([tools / "aapt.exe", "package", "-f", "-M", ROOT / "AndroidManifest.xml", "-I", android,
         "-S", ROOT / "res", "-A", assets, "-F", unsigned])
    with zipfile.ZipFile(unsigned, "a", zipfile.ZIP_STORED) as archive:
        archive.write(BUILD / "dex/classes.dex", "classes.dex")
        for path in sorted((ROOT / "libs").rglob("*.so")):
            archive.write(path, "lib/" + path.relative_to(ROOT / "libs").as_posix())
    aligned = BUILD / "aligned.apk"
    run([tools / "zipalign.exe", "-f", "-P", "16", "4", unsigned, aligned])
    key = BUILD / "development-key.p12"
    if not key.exists():
        run([jdk / "bin/keytool.exe", "-genkeypair", "-keystore", key, "-storepass", "android", "-keypass", "android",
             "-alias", "tiandidao-development", "-dname", "CN=Tiandidao development", "-keyalg", "RSA", "-keysize", "2048", "-validity", "3650"])
    if options.world_sampling_experiment:
        apk_name = "Tiandidao-world-sampling-experiment.apk"
    else:
        apk_name = "Tiandidao-compat-probe.apk"
    apk = BUILD / apk_name
    run([jdk / "bin/java.exe", "-jar", tools / "lib/apksigner.jar", "sign", "--ks", key, "--ks-pass", "pass:android", "--out", apk, aligned])
    run([jdk / "bin/java.exe", "-jar", tools / "lib/apksigner.jar", "verify", "--verbose", apk])
    print("已构建兼容性探测包", apk, flush=True)
    print("SHA256", sha256(apk), flush=True)


if __name__ == "__main__":
    main()
