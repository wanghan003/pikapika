#!/usr/bin/env python3
"""Patch iMMIQ/pikapika and shijie152/pikapika-core for Android/iOS builds.

What it does:
  - core: adds x/mobile, fills ProServerName methods, adds Migration and mobile bridge methods.
  - app:  Flutter 3.50 compatible Android (AGP 9.3.1 / Gradle 9.5.0 / namespace / debug signing /
          low-memory settings, no release lint) and iOS (deployment target 13.0, no codesign team,
          clean build-ipa.sh without gomobile init or bitcode stripping) config patches.
  - pub plugins (--fix-pub-plugins, after `flutter pub get`): inject missing Android namespaces,
          raise legacy compileSdkVersion to 36 (fixes android:attr/lStar link errors), and remove
          legacy v1 `registerWith(PluginRegistry.Registrar ...)` methods removed by Flutter 3.x.

Usage:
  1) Clone iMMIQ/pikapika (app) and shijie152/pikapika-core into app/go:
     python3 tools/patch_mobile_build.py --app . --core ./go
  2) After `flutter pub get`:
     python3 tools/patch_mobile_build.py --app . --fix-pub-plugins
"""
import argparse
import json
import re
import subprocess
from pathlib import Path
from urllib.parse import unquote

GOMOBILE_VERSION = "v0.0.0-20241213221354-a87c1cf6cf46"

MOBILE_GO = '''package mobile

import (
	"os"
	"path/filepath"

	"pikapika/pikapika"
	"pikapika/pikapika/config"
)

func InitApplication(application string) {
	config.InitApplication(application)
}

func FlatInvoke(method string, params string) (string, error) {
	return pikapika.FlatInvoke(method, params)
}

func EventNotify(notify EventNotifyHandler) {
	pikapika.SetEventNotify(notify.OnNotify)
}

type EventNotifyHandler interface {
	OnNotify(message string)
}

// Migration moves legacy iOS Documents data into Application Support when present.
func Migration(documentsPath, applicationSupportPath string) {
	if documentsPath == "" || applicationSupportPath == "" || documentsPath == applicationSupportPath {
		return
	}
	for _, name := range []string{"databases", "pictures", "download"} {
		src := filepath.Join(documentsPath, name)
		dst := filepath.Join(applicationSupportPath, name)
		if info, err := os.Stat(src); err != nil || !info.IsDir() {
			continue
		}
		if _, err := os.Stat(dst); err == nil {
			continue
		}
		_ = os.MkdirAll(filepath.Dir(dst), 0755)
		_ = os.Rename(src, dst)
	}
}
'''

SETTINGS_GRADLE = '''pluginManagement {
    def flutterSdkPath = {
        def properties = new Properties()
        file("local.properties").withInputStream { properties.load(it) }
        def flutterSdkPath = properties.getProperty("flutter.sdk")
        assert flutterSdkPath != null, "flutter.sdk not set in local.properties"
        return flutterSdkPath
    }()

    includeBuild("$flutterSdkPath/packages/flutter_tools/gradle")

    repositories {
        google()
        mavenCentral()
        gradlePluginPortal()
    }
}

plugins {
    id "dev.flutter.flutter-plugin-loader" version "1.0.0"
    id "com.android.application" version "9.3.1" apply false
    id "org.jetbrains.kotlin.android" version "2.4.20" apply false
}

include ":app"
'''

BUILD_GRADLE = '''allprojects {
    repositories {
        google()
        mavenCentral()
    }
}

rootProject.buildDir = '../build'
subprojects {
    project.buildDir = "${rootProject.buildDir}/${project.name}"
}
subprojects {
    project.evaluationDependsOn(':app')
}

tasks.register("clean", Delete) {
    delete rootProject.buildDir
}
'''

APP_BUILD_GRADLE = '''plugins {
    id 'com.android.application'
    id 'kotlin-android'
    id 'dev.flutter.flutter-gradle-plugin'
}

android {
    namespace 'opensource.pikapika.lurisan'
    compileSdk flutter.compileSdkVersion
    ndkVersion flutter.ndkVersion

    compileOptions {
        sourceCompatibility JavaVersion.VERSION_17
        targetCompatibility JavaVersion.VERSION_17
    }

    sourceSets {
        main.java.srcDirs += 'src/main/kotlin'
    }

    defaultConfig {
        applicationId "opensource.pikapika.lurisan"
        minSdkVersion flutter.minSdkVersion
        targetSdkVersion flutter.targetSdkVersion
        versionCode flutter.versionCode
        versionName flutter.versionName
    }

    buildTypes {
        release {
            signingConfig signingConfigs.debug
        }
    }

    lint {
        checkReleaseBuilds false
        abortOnError false
    }
}

kotlin {
    compilerOptions {
        jvmTarget = org.jetbrains.kotlin.gradle.dsl.JvmTarget.JVM_17
    }
}

flutter {
    source '../..'
}

dependencies {
    implementation 'org.jetbrains.kotlinx:kotlinx-coroutines-android:1.7.1'
    implementation fileTree(dir: "../../go/mobile/lib", include: ["*.jar", "*.aar"])
}
'''

WRAPPER_PROPERTIES = '''distributionBase=GRADLE_USER_HOME
distributionPath=wrapper/dists
zipStoreBase=GRADLE_USER_HOME
zipStorePath=wrapper/dists
distributionUrl=https\\://services.gradle.org/distributions/gradle-9.5.0-bin.zip
'''

GRADLE_PROPERTIES = '''org.gradle.jvmargs=-Xmx1024m -Xms128m -XX:MaxMetaspaceSize=512m -XX:+UseSerialGC -XX:MaxHeapFreeRatio=40 -XX:MinHeapFreeRatio=10 -Dfile.encoding=UTF-8
org.gradle.workers.max=1
org.gradle.parallel=false
org.gradle.daemon=false
android.useAndroidX=true
android.enableJetifier=false
android.nonTransitiveRClass=false
kotlin.compiler.execution.strategy=in-process
kotlin.daemon.jvmargs=-Xmx512m
kotlin.incremental=false
'''

VIEWLOG_PINNED_GO = '''package pikapika

import (
	"encoding/json"
	"strings"

	"pikapika/pikapika/database/comic_center"
)

func setViewLogPinned(params string) error {
	var p struct {
		ComicId string `json:"comicId"`
		Pinned  bool   `json:"pinned"`
	}
	if err := json.Unmarshal([]byte(params), &p); err != nil {
		return err
	}
	return comic_center.SetViewLogPinned(p.ComicId, p.Pinned)
}

func deleteViewLogs(ids string) {
	for _, id := range strings.Split(ids, ",") {
		id = strings.TrimSpace(id)
		if id != "" {
			comic_center.DeleteViewLog(id)
		}
	}
}

func viewComics(ids string) error {
	for _, id := range strings.Split(ids, ",") {
		id = strings.TrimSpace(id)
		if id == "" {
			continue
		}
		if err := viewComic(id); err != nil {
			return err
		}
	}
	return nil
}
'''

COMIC_CENTER_PINNED_GO = '''package comic_center

import (
	"strings"
	"time"
)

func SetViewLogPinned(ids string, pinned bool) error {
	mutex.Lock()
	defer mutex.Unlock()
	var value int64
	if pinned {
		value = time.Now().UnixMilli()
	}
	for _, id := range strings.Split(ids, ",") {
		id = strings.TrimSpace(id)
		if id == "" {
			continue
		}
		if err := db.Model(&ComicView{}).Where("id = ?", id).Update("pinned_at", value).Error; err != nil {
			return err
		}
	}
	return nil
}
'''

BUILD_IPA_SH = '''#!/usr/bin/env bash
# Build unsigned iOS IPA: build/nosign.ipa (requires macOS + Xcode + CocoaPods)
set -euo pipefail

cd "$( cd "$( dirname "$0"  )" && pwd  )/.."

(cd go/mobile && mkdir -p lib && gomobile bind -iosversion 13.0 -target=ios -o lib/Mobile.xcframework ./)
flutter build ios --release --no-codesign

rm -rf build/Payload build/nosign.ipa
mkdir -p build/Payload
mv build/ios/iphoneos/Runner.app build/Payload/
(cd build && zip -qry nosign.ipa Payload)
'''


def patch_core(core: Path) -> None:
    if not core.is_dir():
        raise SystemExit(f"core directory not found: {core}")

    gomod = core / "go.mod"
    txt = gomod.read_text(encoding="utf-8")
    if "golang.org/x/mobile" not in txt:
        subprocess.run(
            ["go", "get", f"golang.org/x/mobile/bind@{GOMOBILE_VERSION}"],
            cwd=core,
            check=True,
        )
    subprocess.run(["go", "get", "./..."], cwd=core, check=True)

    pika_go = core / "pikapika" / "pikapika.go"
    src = pika_go.read_text(encoding="utf-8")
    if 'case "getProServerName":' not in src:
        anchor = '\tcase "loadProperties":\n\t\treturn loadProperties(params)\n'
        assert anchor in src, "FlatInvoke loadProperties anchor not found"
        addition = (
            anchor
            + '\tcase "getProServerName":\n'
            + '\t\treturn properties.LoadProperty("proServerName", "")\n'
            + '\tcase "setProServerName":\n'
            + '\t\treturn "", properties.SaveProperty("proServerName", params)\n'
        )
        src = src.replace(anchor, addition, 1)
        pika_go.write_text(src, encoding="utf-8")

    # --- v1.8.23 additions: pinned view logs, multi-select delete/view ---
    src = pika_go.read_text(encoding="utf-8")
    if 'case "setViewLogPinned":' not in src:
        anchor = '\tcase "deleteViewLog":\n\t\tcomic_center.DeleteViewLog(params)\n\t\treturn "", nil\n'
        assert anchor in src, "FlatInvoke deleteViewLog anchor not found"
        replacement = (
            '\tcase "deleteViewLog":\n'
            + '\t\tdeleteViewLogs(params)\n'
            + '\t\treturn "", nil\n'
            + '\tcase "setViewLogPinned":\n'
            + '\t\treturn "", setViewLogPinned(params)\n'
        )
        src = src.replace(anchor, replacement, 1)
    src = src.replace(
        '\tcase "viewComic":\n\t\treturn "", viewComic(params)\n',
        '\tcase "viewComic":\n\t\treturn "", viewComics(params)\n',
        1,
    )
    pika_go.write_text(src, encoding="utf-8")

    (core / "pikapika" / "viewlog_pinned.go").write_text(VIEWLOG_PINNED_GO, encoding="utf-8")

    cc = core / "pikapika" / "database" / "comic_center"
    ent = cc / "entities.go"
    et = ent.read_text(encoding="utf-8")
    if 'json:"pinnedAt"' not in et:
        old = '\tLastViewPictureRank int32     `json:"lastViewPictureRank"`\n}'
        assert old in et, "ComicView struct anchor not found"
        et = et.replace(
            old,
            '\tLastViewPictureRank int32     `json:"lastViewPictureRank"`\n'
            + '\tPinnedAt            int64     `json:"pinnedAt"`\n}',
            1,
        )
        ent.write_text(et, encoding="utf-8")

    ctr = cc / "center.go"
    ct = ctr.read_text(encoding="utf-8")
    ct = ct.replace(
        'Order("last_view_time DESC")',
        'Order("pinned_at DESC, last_view_time DESC")',
    )
    ctr.write_text(ct, encoding="utf-8")
    (cc / "pinned.go").write_text(COMIC_CENTER_PINNED_GO, encoding="utf-8")

    mobile_go = core / "mobile" / "mobile.go"
    mobile_go.write_text(MOBILE_GO, encoding="utf-8")
    print(f"[core] patched {core}")


def patch_app(app: Path) -> None:
    for rel in ["lib/screens/components/Images.dart", "lib/screens/components/PkzImages.dart"]:
        p = app / rel
        t = p.read_text(encoding="utf-8")
        t = t.replace("dart:ui' as ui show Codec, ImageDecoder", "dart:ui' as ui show Codec")
        p.write_text(t, encoding="utf-8")

    (app / "android/settings.gradle").write_text(SETTINGS_GRADLE, encoding="utf-8")
    (app / "android/build.gradle").write_text(BUILD_GRADLE, encoding="utf-8")
    (app / "android/app/build.gradle").write_text(APP_BUILD_GRADLE, encoding="utf-8")
    (app / "android/gradle/wrapper/gradle-wrapper.properties").write_text(WRAPPER_PROPERTIES, encoding="utf-8")
    (app / "android/gradle.properties").write_text(GRADLE_PROPERTIES, encoding="utf-8")

    for variant in ["main", "debug", "profile"]:
        mp = app / f"android/app/src/{variant}/AndroidManifest.xml"
        if mp.exists():
            mt = mp.read_text(encoding="utf-8")
            mt = re.sub(r'(<manifest[^>]*?)\s+package="[^"]*"', r"\1", mt, count=1)
            mp.write_text(mt, encoding="utf-8")

    app_delegate = app / "ios/Runner/AppDelegate.swift"
    if app_delegate.exists():
        adt = app_delegate.read_text(encoding="utf-8")
        adt = adt.replace("self.window.rootViewController", "self.window?.rootViewController")
        adt = adt.replace("self.window!?.rootViewController", "self.window?.rootViewController")
        app_delegate.write_text(adt, encoding="utf-8")

    pbx = app / "ios/Runner.xcodeproj/project.pbxproj"
    pt = pbx.read_text(encoding="utf-8")
    pt = re.sub(r"IPHONEOS_DEPLOYMENT_TARGET = \d+\.\d+;", "IPHONEOS_DEPLOYMENT_TARGET = 13.0;", pt)
    pbx.write_text(pt, encoding="utf-8")

    plist = app / "ios/Flutter/AppFrameworkInfo.plist"
    if plist.exists():
        plt = plist.read_text(encoding="utf-8")
        plt = re.sub(
            r"(<key>MinimumOSVersion</key>\s*<string>)[^<]+(</string>)",
            r"\g<1>13.0\g<2>",
            plt,
        )
        plist.write_text(plt, encoding="utf-8")

    podfile = app / "ios/Podfile"
    pod_t = podfile.read_text(encoding="utf-8")
    pod_t = re.sub(r"#\s*platform :ios,\s*'[^']+'", "platform :ios, '13.0'", pod_t)
    pod_t = re.sub(
        r'IPHONEOS_DEPLOYMENT_TARGET"\]\s*=\s*"[^"]+"',
        'IPHONEOS_DEPLOYMENT_TARGET"] = "13.0"',
        pod_t,
    )
    podfile.write_text(pod_t, encoding="utf-8")

    for sh in (app / "scripts").glob("*.sh"):
        s = sh.read_text(encoding="utf-8")
        s = s.replace("-iosversion 11.0", "-iosversion 13.0")
        s = re.sub(r"^gomobile init\s*\n", "", s, flags=re.M)
        sh.write_text(s, encoding="utf-8")

    ipa_sh = app / "scripts/build-ipa.sh"
    ipa_sh.write_text(BUILD_IPA_SH, encoding="utf-8")
    ipa_sh.chmod(0o755)

    pt = re.sub(r'DEVELOPMENT_TEAM = [^;]*;', 'DEVELOPMENT_TEAM = "";', pt)
    pbx.write_text(pt, encoding="utf-8")

    lock = app / "ios/Podfile.lock"
    if lock.exists():
        lock.unlink()

    print(f"[app] patched {app}")


def _strip_legacy_register_with(src: str) -> str:
    needle = "public static void registerWith("
    while needle in src:
        idx = src.index(needle)
        start = src.rfind("\n", 0, idx) + 1
        # Include annotation lines directly above the method (none are @Override for registerWith).
        while True:
            prev_end = start - 1
            prev_start = src.rfind("\n", 0, prev_end - 1) + 1 if prev_end > 0 else 0
            prev_line = src[prev_start:prev_end].strip()
            if prev_line.startswith("@") and prev_line != "@Override":
                start = prev_start
            else:
                break
        open_brace = src.index("{", idx)
        depth = 0
        end = open_brace
        while end < len(src):
            ch = src[end]
            if ch == "{":
                depth += 1
            elif ch == "}":
                depth -= 1
                if depth == 0:
                    end += 1
                    break
            end += 1
        while end < len(src) and src[end] in " \t":
            end += 1
        if end < len(src) and src[end] == "\n":
            end += 1
        src = src[:start] + src[end:]
    return re.sub(r"\n{3,}", "\n\n", src)


def _patch_legacy_plugin_java(text: str) -> str:
    if "PluginRegistry.Registrar" not in text and "registerWith(" not in text:
        return text
    text = _strip_legacy_register_with(text)
    # permission_handler_android keeps a v1-only Registrar field and branch.
    if "PermissionHandlerPlugin" in text and "pluginRegistrar" in text:
        text = re.sub(
            r"^[ \t]*@Nullable private [^\n]*PluginRegistry\.Registrar pluginRegistrar;[ \t]*\n",
            "",
            text,
            flags=re.M,
        )
        branch = (
            "        if (this.pluginRegistrar != null) {\n"
            "            this.pluginRegistrar.addActivityResultListener(this.permissionManager);\n"
            "            this.pluginRegistrar.addRequestPermissionsResultListener(this.permissionManager);\n"
            "        } else if (pluginBinding != null) {"
        )
        if branch in text:
            text = text.replace(branch, "        if (pluginBinding != null) {", 1)
        text = text.replace(
            " * <p>Call {@link #registerWith(io.flutter.plugin.common.PluginRegistry.Registrar)} to register an\n"
            " * implementation of this that uses the stable {@code io.flutter.plugin.common} package.\n",
            "",
            1,
        )
    if "PluginRegistry.Registrar" not in text and "PluginRegistry." not in text.replace(
        "import io.flutter.plugin.common.PluginRegistry;", ""
    ):
        text = text.replace("import io.flutter.plugin.common.PluginRegistry;\n", "")
    return text


def fix_pub_plugins(app: Path) -> None:
    cfg_path = app / ".dart_tool" / "package_config.json"
    cfg = json.loads(cfg_path.read_text(encoding="utf-8"))
    patched = []
    java_patched = []
    jcenter_patched = []
    for pkg in cfg.get("packages", []):
        root_uri = pkg.get("rootUri", "")
        if not root_uri.startswith("file://"):
            continue
        root = Path(unquote(root_uri[7:]))
        gradle = root / "android" / "build.gradle"
        manifest = root / "android" / "src" / "main" / "AndroidManifest.xml"
        if not gradle.is_file():
            continue
        gtext = gradle.read_text(encoding="utf-8")
        gtext_new = re.sub(
            r"\b(compileSdkVersion|compileSdk)(\s*=?\s*)(\d+)\b",
            lambda m: f"{m.group(1)}{m.group(2)}36" if int(m.group(3)) < 36 else m.group(0),
            gtext,
        )
        if re.search(r"\bjcenter\(\)", gtext_new):
            # Gradle 9 removed jcenter(); fall back to mavenCentral().
            gtext_new = re.sub(r"\bjcenter\(\)", "mavenCentral()", gtext_new)
            jcenter_patched.append(pkg.get("name"))
        if gtext_new != gtext:
            gtext = gtext_new
            gradle.write_text(gtext, encoding="utf-8")
        if not re.search(r"\bnamespace\b", gtext) and manifest.is_file():
            mtext = manifest.read_text(encoding="utf-8")
            m = re.search(r'package="([^"]+)"', mtext)
            if m:
                namespace = m.group(1)
                if "android {" not in gtext:
                    raise SystemExit(f"cannot inject namespace into {gradle}: no android block")
                gtext = gtext.replace("android {", f"android {{\n    namespace '{namespace}'", 1)
                gradle.write_text(gtext, encoding="utf-8")
                mtext = re.sub(r'(<manifest[^>]*?)\s+package="[^"]*"', r"\1", mtext, count=1)
                manifest.write_text(mtext, encoding="utf-8")
                patched.append((pkg.get("name"), namespace))

        src_dir = root / "android" / "src"
        if src_dir.is_dir():
            for jf in list(src_dir.rglob("*.java")):
                jt = jf.read_text(encoding="utf-8")
                nt = _patch_legacy_plugin_java(jt)
                if nt != jt:
                    jf.write_text(nt, encoding="utf-8")
                    java_patched.append((pkg.get("name"), jf.name))

    for name, ns in patched:
        print(f"[plugin] namespace '{ns}' added to {name}")
    for name, fname in java_patched:
        print(f"[plugin] removed legacy registerWith from {name} ({fname})")
    for name in jcenter_patched:
        print(f"[plugin] replaced jcenter() with mavenCentral() in {name}")


def main() -> None:
    ap = argparse.ArgumentParser()
    ap.add_argument("--app", type=Path)
    ap.add_argument("--core", type=Path)
    ap.add_argument("--fix-pub-plugins", action="store_true")
    args = ap.parse_args()

    if args.core:
        patch_core(args.core.resolve())
    if args.app:
        app = args.app.resolve()
        patch_app(app)
        if args.fix_pub_plugins:
            fix_pub_plugins(app)


if __name__ == "__main__":
    main()
