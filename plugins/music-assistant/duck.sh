#!/system/bin/sh
cd "$OPENSTATION_PLUGIN_DIR" || exit 1
export CLASSPATH="$OPENSTATION_PLUGIN_DIR/plugin.jar"
runtime=/system/bin/app_process
if [ -x /system/bin/app_process64 ]; then runtime=/system/bin/app_process64; fi
exec "$runtime" /system/bin MaDucking "$1" 2>/dev/null
