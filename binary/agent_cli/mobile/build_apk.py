#!/usr/bin/env python3
"""agent_cli 手机壳(Android WebView)打包器 —— 不用 Gradle / Android Studio。

链路(与 docs/mobile-ui-design.md §11 那套手工流程一致):
    aapt2 compile -> aapt2 link(+R.java) -> javac -> jar -> d8 -> 注入 classes.dex
    -> zipalign -> apksigner

工具链默认取 E:/libs/android-min(只用到其中四样: jdk11 / build-tools/29.0.3 /
platforms/android-29/android.jar / platform-tools), 用 --android-root 或环境变量
JZ_ANDROID_SDK_DIR 覆盖。

默认 server 地址是**资源**: res/values/strings.xml 的 default_server_url。
换地址两种方式(都不用改代码):
    python binary/agent_cli/mobile/build_apk.py --server-url http://192.168.1.10:8088/
        # 打包时覆盖, 源文件不动
    # 或者直接改 res/values/strings.xml 再打一次(打出来的包就指向你的 server)
装上之后用户在应用里还能改: 连不上会弹地址框, 页面访问 jz://settings 也能唤起。

用法:
    python binary/agent_cli/mobile/build_apk.py                 # 产出 <repo>/build/mobile/jzagent-mobile.apk
    python .../build_apk.py --install
        # 装到 USB 连着的真机并打开: 不给 --url 就用应用里记住的地址
        # (默认 = res/values/strings.xml 里的地址, 现为群聊域名, 打开直接到 /chat)
    python .../build_apk.py --install --url http://192.168.1.10:8088/
        # --url 只作用于这次 am start 的启动参数(不改资源), 适合临时连一台 server
"""

import argparse
import os
import shutil
import subprocess
import sys
import zipfile
from pathlib import Path

MOBILE_DIR = Path(__file__).resolve().parent
REPO_ROOT = MOBILE_DIR.parents[2]          # binary/agent_cli/mobile -> 仓库根

PACKAGE = "com.jz.agentcli.mobile"
APK_NAME = "jzagent-mobile.apk"
MIN_SDK = 21
TARGET_SDK = 29


def fail(msg):
    print("[build_apk] " + msg, file=sys.stderr)
    sys.exit(1)


def run(cmd, tag):
    print("[build_apk] " + tag)
    rc = subprocess.call([str(c) for c in cmd])
    if rc != 0:
        fail("%s failed (exit %d)" % (tag, rc))


def patch_server_url(res_dir, url):
    """把 res/values/strings.xml 的 default_server_url 换成 url(构建用的临时副本, 不动仓库文件)。"""
    import re
    xml = res_dir / "values" / "strings.xml"
    if not xml.is_file():
        fail("missing " + str(xml) + " (它放着内置默认 server 地址 default_server_url)")
    text = xml.read_text(encoding="utf-8")
    pat = re.compile(r'(<string\s+name="default_server_url"\s*>)(.*?)(</string>)', re.S)
    if not pat.search(text):
        fail("strings.xml has no default_server_url entry")
    xml.write_text(pat.sub(lambda m: m.group(1) + url + m.group(3), text, count=1),
                   encoding="utf-8", newline="\n")
    return url


def read_server_url(res_dir):
    """读 res/values/strings.xml 里生效的 default_server_url(打日志用)。"""
    import re
    xml = res_dir / "values" / "strings.xml"
    if not xml.is_file():
        return "(missing strings.xml)"
    m = re.search(r'<string\s+name="default_server_url"\s*>(.*?)</string>',
                  xml.read_text(encoding="utf-8"), re.S)
    return m.group(1).strip() if m else "(missing default_server_url)"


def resolve_root(arg):
    root = Path(arg or os.environ.get("JZ_ANDROID_SDK_DIR") or "E:/libs/android-min")
    need = {
        "jdk11/bin/javac.exe": root / "jdk11/bin/javac.exe",
        "build-tools/29.0.3/aapt2.exe": root / "build-tools/29.0.3/aapt2.exe",
        "platforms/android-29/android.jar": root / "platforms/android-29/android.jar",
    }
    missing = [k for k, p in need.items() if not p.is_file()]
    if missing:
        fail("Android toolchain incomplete under %s (missing %s); "
             "point --android-root or JZ_ANDROID_SDK_DIR at a dir with jdk11/build-tools/platforms"
             % (root, ", ".join(missing)))
    return root


def main():
    ap = argparse.ArgumentParser(description="agent_cli 手机壳 APK 打包(免 Gradle)")
    ap.add_argument("--android-root", default=None,
                    help="Android 工具链根目录(默认 E:/libs/android-min 或 JZ_ANDROID_SDK_DIR)")
    ap.add_argument("--out", default=str(REPO_ROOT / "build" / "mobile"),
                    help="产物目录(默认 <repo>/build/mobile)")
    ap.add_argument("--version-code", type=int, default=1)
    ap.add_argument("--version-name", default="1.0")
    ap.add_argument("--install", action="store_true", help="装到已连接的设备(adb install -r)")
    ap.add_argument("--server-url", default=None,
                    help="写进 APK 的默认 server 地址(覆盖 res/values/strings.xml, 不改源文件)")
    ap.add_argument("--url", default=None, help="配合 --install: 只作用于这次 am start(不改资源)")
    ap.add_argument("--serial", default=None, help="配合 --install: adb -s <serial>")
    args = ap.parse_args()

    root = resolve_root(args.android_root)
    jdk = root / "jdk11"
    bt = root / "build-tools" / "29.0.3"
    android_jar = root / "platforms" / "android-29" / "android.jar"
    adb = root / "platform-tools" / "adb.exe"

    java = jdk / "bin" / "java.exe"
    javac = jdk / "bin" / "javac.exe"
    jar = jdk / "bin" / "jar.exe"
    keytool = jdk / "bin" / "keytool.exe"

    out_dir = Path(args.out)
    work = out_dir / "work"
    if work.exists():
        shutil.rmtree(work)
    (work / "classes").mkdir(parents=True)
    (work / "dex").mkdir(parents=True)

    # 1) 资源: 复制到 work 再改(仓库的 res 不动)。内置默认 server 地址就在这里面,
    #    --server-url 只改这份临时副本; 链接时顺带生成 R.java, 下面 javac 要用。
    res_dir = work / "res"
    shutil.copytree(MOBILE_DIR / "res", res_dir)
    if args.server_url:
        u = args.server_url.strip()
        if "://" not in u:
            u = "http://" + u                  # 与运行期 normalize 同口径, 免得打进去一个裸 host
        patch_server_url(res_dir, u)
    print("[build_apk] default server url: " + read_server_url(res_dir))

    run([bt / "aapt2.exe", "compile", "--dir", res_dir, "-o", work / "res.zip"], "aapt2 compile")
    gen = work / "gen"
    gen.mkdir(parents=True)
    # 编译产物按位置传(aapt2 的 -R 是"给已有包里做覆盖", 当普通资源用会报 does not override)
    run([bt / "aapt2.exe", "link", "-o", work / "base.apk", "-I", android_jar,
         "--manifest", MOBILE_DIR / "AndroidManifest.xml",
         work / "res.zip",
         "--java", gen,
         "--min-sdk-version", str(MIN_SDK), "--target-sdk-version", str(TARGET_SDK),
         "--version-code", str(args.version_code), "--version-name", args.version_name], "aapt2 link")

    # 2) Java -> class(R.java 是上一步生成的, 一起编; android.jar 当 bootclasspath 对齐 API 29)
    sources = sorted(str(p) for p in (MOBILE_DIR / "src").rglob("*.java"))
    if not sources:
        fail("no Java sources under " + str(MOBILE_DIR / "src"))
    sources += sorted(str(p) for p in gen.rglob("*.java"))
    run([javac, "-encoding", "UTF-8", "-source", "8", "-target", "8",
         "-bootclasspath", android_jar, "-d", work / "classes"] + sources, "javac")

    # 3) class -> jar(d8 只吃 jar/class 集合)
    run([jar, "cf", work / "classes.jar", "-C", work / "classes", "."], "jar")

    # 4) jar -> dex(desugar, min-api 与清单一致)
    run([java, "-cp", bt / "lib" / "d8.jar", "com.android.tools.r8.D8",
         "--lib", android_jar, "--min-api", str(MIN_SDK),
         "--output", work / "dex", work / "classes.jar"], "d8")

    # 5) 把 classes.dex 塞进 apk(aapt2 不认识 dex; 追加条目即可)
    with zipfile.ZipFile(work / "base.apk", "a") as z:
        z.write(work / "dex" / "classes.dex", "classes.dex")

    # 6) 对齐(必须在签名前; v2/v3 签名把整包内容按对齐后的偏移写进签名块)
    run([bt / "zipalign.exe", "-f", "-p", "4", work / "base.apk", work / "aligned.apk"], "zipalign")

    # 7) 签名: 没有 debug keystore 就现造一个(放在产物目录, 不进仓库)
    ks = out_dir / "debug.keystore"
    if not ks.is_file():
        run([keytool, "-genkeypair", "-keystore", ks, "-storetype", "PKCS12",
             "-storepass", "android", "-keypass", "android", "-alias", "androiddebugkey",
             "-keyalg", "RSA", "-keysize", "2048", "-validity", "10000",
             "-dname", "CN=Android Debug,O=Android,C=US"], "keytool (debug keystore)")

    apk = out_dir / APK_NAME
    run([java, "-jar", bt / "lib" / "apksigner.jar", "sign",
         "--ks", ks, "--ks-pass", "pass:android", "--key-pass", "pass:android",
         "--out", apk, work / "aligned.apk"], "apksigner sign")
    run([java, "-jar", bt / "lib" / "apksigner.jar", "verify", "--verbose", apk], "apksigner verify")

    print("[build_apk] APK: %s (%.1f KB)" % (apk, apk.stat().st_size / 1024.0))

    if args.install:
        if not adb.is_file():
            fail("找不到 adb: " + str(adb))
        base = [adb] + (["-s", args.serial] if args.serial else [])
        run(base + ["install", "-r", apk], "adb install")
        start = base + ["shell", "am", "start", "-n", PACKAGE + "/.MainActivity"]
        if args.url:
            start += ["-e", "url", args.url]
        run(start, "adb am start")
    else:
        # 提示行一律 ASCII: Windows 控制台用 cp936 时中文会乱码(注释/仓库文档仍用中文)
        manual = ('%s install -r "%s"' % (adb, apk))
        print("[build_apk] install on device:\n  " + manual)


if __name__ == "__main__":
    main()
