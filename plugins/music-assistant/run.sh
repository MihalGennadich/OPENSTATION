#!/system/bin/sh
cd "$OPENSTATION_PLUGIN_DIR" || exit 1
export CLASSPATH="$OPENSTATION_PLUGIN_DIR/plugin.jar"
runtime=/system/bin/app_process
if [ -x /system/bin/app_process64 ]; then runtime=/system/bin/app_process64; fi
# Keep the original one-shot implementation on other architectures.
if [ "$(uname -m)" = aarch64 ] && [ -f ./worker-client ]; then
    [ -x ./worker-client ] || chmod 755 ./worker-client || exit 1
    exec ./worker-client "$1" openstation.ma.ace5609133d95bbe "$runtime"
fi
exec "$runtime" /system/bin MusicAssistantPlugin "$1" 2>/dev/null
