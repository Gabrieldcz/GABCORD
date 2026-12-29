#!/usr/bin/env bash
# Gera o GABCORD.apk só com build-tools 34 + android.jar (API 28): sem Gradle, sem AndroidX, sem código nativo.
set -euo pipefail
cd "$(dirname "$0")"
SDK=${ANDROID_SDK_DIR:-$HOME/FireTV-tools/sdk}
BT=$SDK/android-14
JAR=$SDK/android-9/android.jar
VER_CODE=${VER_CODE:-2}
VER_NAME=${VER_NAME:-1.0.1}
rm -rf out && mkdir -p out/gen out/obj out/dex

"$BT/aapt2.exe" compile --dir res -o out/res.zip
"$BT/aapt2.exe" link -o out/base.apk -I "$JAR" --manifest AndroidManifest.xml \
  --java out/gen --min-sdk-version 24 --target-sdk-version 28 \
  --version-code "$VER_CODE" --version-name "$VER_NAME" out/res.zip

javac -encoding UTF-8 -nowarn -Xlint:-options -source 8 -target 8 \
  -bootclasspath "$(cygpath -w "$JAR");$(cygpath -w "$BT/core-lambda-stubs.jar")" -d out/obj \
  $(find src out/gen -name '*.java')

python -I tools/strip_method_parameters.py out/obj
(cd out/obj && jar cf ../classes.jar .)
java -cp "$(cygpath -w "$BT/lib/d8.jar")" com.android.tools.r8.D8 --release --min-api 24 \
  --lib "$(cygpath -w "$JAR")" --output "$(cygpath -w out/dex)" "$(cygpath -w out/classes.jar)"

python -I -c "import zipfile,sys; z=zipfile.ZipFile(sys.argv[1],'a',zipfile.ZIP_DEFLATED); z.write(sys.argv[2],'classes.dex'); z.close()" out/base.apk out/dex/classes.dex
"$BT/zipalign.exe" -f -p 4 out/base.apk out/aligned.apk

# Chave de assinatura: fica fora do repositório (nunca publicar)
KS=${GABCORD_KEYSTORE:-$HOME/Documents/claude-trabalho/gabcord-mobile/gabcord-android.jks}
KP=${GABCORD_KEYPASS:-gabcord-mobile}
mkdir -p "$(dirname "$KS")"
[ -f "$KS" ] || keytool -genkeypair -keystore "$(cygpath -w "$KS")" -alias gabcord -keyalg RSA -keysize 2048 \
  -validity 10000 -storepass "$KP" -keypass "$KP" -dname "CN=GABCORD" >/dev/null 2>&1
java -jar "$(cygpath -w "$BT/lib/apksigner.jar")" sign --ks "$(cygpath -w "$KS")" --ks-pass pass:"$KP" \
  --out "$(cygpath -w out/GABCORD.apk)" "$(cygpath -w out/aligned.apk)"
ls -l out/GABCORD.apk
