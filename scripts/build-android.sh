#!/usr/bin/env bash
set -euo pipefail

ROOT="$(cd "$(dirname "${BASH_SOURCE[0]}")/.." && pwd)"
SDK="${ANDROID_HOME:-${ANDROID_SDK_ROOT:-$HOME/Library/Android/sdk}}"

# --- Java ---------------------------------------------------------------
if [[ -z "${JAVA_HOME:-}" ]]; then
  for candidate in \
    /opt/homebrew/opt/openjdk@21 \
    /opt/homebrew/opt/openjdk \
    /usr/local/opt/openjdk@21 \
    "$HOME/Library/Java/Android Studio.app/Contents/jbr/Contents/Home"; do
    if [[ -x "$candidate/bin/java" ]]; then
      JAVA_HOME="$candidate"
      break
    fi
  done
fi
if [[ -z "${JAVA_HOME:-}" || ! -x "$JAVA_HOME/bin/java" ]]; then
  echo "error: JDK 17+ not found. Install with: brew install openjdk@21" >&2
  exit 1
fi
export JAVA_HOME

# --- Android SDK --------------------------------------------------------
if [[ ! -f "$SDK/platforms/android-34/android.jar" ]]; then
  echo "error: Android SDK platform 34 not found under $SDK" >&2
  echo "       install it with Android Studio's SDK Manager" >&2
  exit 1
fi
export ANDROID_HOME="$SDK"
export ANDROID_SDK_ROOT="$SDK"

# --- Gradle -------------------------------------------------------------
GRADLE="${GRADLE:-}"
if [[ -z "$GRADLE" ]]; then
  for candidate in \
    "$ROOT/.tools/gradle-8.7/bin/gradle" \
    "$ROOT/build-tools-dl/gradle-8.7/bin/gradle"; do
    if [[ -x "$candidate" ]]; then
      GRADLE="$candidate"
      break
    fi
  done
fi
if [[ -z "$GRADLE" ]] && command -v gradle >/dev/null 2>&1; then
  GRADLE="$(command -v gradle)"
fi
if [[ -z "$GRADLE" ]]; then
  echo "gradle 8.7 not found, downloading into .tools ..."
  mkdir -p "$ROOT/.tools"
  curl -L --fail --retry 3 -o "$ROOT/.tools/gradle.zip" \
    https://services.gradle.org/distributions/gradle-8.7-bin.zip
  unzip -q -o "$ROOT/.tools/gradle.zip" -d "$ROOT/.tools"
  rm -f "$ROOT/.tools/gradle.zip"
  GRADLE="$ROOT/.tools/gradle-8.7/bin/gradle"
fi

echo "==> building Android APK"
"$GRADLE" -p "$ROOT/android" --no-daemon assembleDebug

APK="$ROOT/android/app/build/outputs/apk/debug/app-debug.apk"
mkdir -p "$ROOT/dist"
cp -f "$APK" "$ROOT/dist/lwmmic-android.apk"

AAPT="$(find "$SDK/build-tools" -maxdepth 2 -type f -name aapt 2>/dev/null | sort -V | tail -1 || true)"
VERSION="1 1.0.0"
if [[ -n "$AAPT" ]]; then
  PARSED="$("$AAPT" dump badging "$ROOT/dist/lwmmic-android.apk" 2>/dev/null \
    | sed -n "s/.*versionCode='\([0-9]*\)'.*versionName='\([^']*\)'.*/\1 \2/p" \
    | head -1)"
  [[ -n "$PARSED" ]] && VERSION="$PARSED"
fi
printf '%s\n' "$VERSION" > "$ROOT/dist/android-version.txt"
echo "==> $ROOT/dist/lwmmic-android.apk (version $VERSION)"
