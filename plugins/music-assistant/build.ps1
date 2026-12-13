param(
    [Parameter(Mandatory=$true)][string]$Sdk,
    [Parameter(Mandatory=$true)][string]$JavaHome,
    [string]$BuildTools = '35.0.0',
    [string]$Platform = 'android-34',
    [string]$Ndk = ''
)
$ErrorActionPreference = 'Stop'
if (!$Ndk) { $Ndk = "$Sdk/ndk/android-ndk-r27c" }
$llvm = "$Ndk/toolchains/llvm/prebuilt/windows-x86_64/bin"
foreach ($required in @("$Sdk/platforms/$Platform/android.jar", "$Sdk/build-tools/$BuildTools/lib/d8.jar", "$JavaHome/bin/javac.exe", "$JavaHome/bin/java.exe", "$JavaHome/bin/jar.exe", "$llvm/aarch64-linux-android28-clang++.cmd", "$llvm/llvm-strip.exe")) {
    if (!(Test-Path -LiteralPath $required -PathType Leaf)) { throw "Build dependency missing: $required" }
}
# A fresh directory prevents removed Java classes from leaking into a new release.
$build = Join-Path $PSScriptRoot ('.build/' + [Guid]::NewGuid().ToString('N'))
New-Item -ItemType Directory -Force "$build/classes", "$build/dex" | Out-Null
& "$JavaHome/bin/javac.exe" -encoding UTF-8 -source 8 -target 8 -classpath "$Sdk/platforms/$Platform/android.jar" -d "$build/classes" "$PSScriptRoot/MusicAssistantPlugin.java" "$PSScriptRoot/MaDucking.java" "$PSScriptRoot/MaLifecycle.java"
if ($LASTEXITCODE) { throw 'javac failed' }
$classes = Get-ChildItem -LiteralPath "$build/classes" -Filter '*.class' | Sort-Object Name | ForEach-Object FullName
& "$JavaHome/bin/java.exe" -cp "$Sdk/build-tools/$BuildTools/lib/d8.jar" com.android.tools.r8.D8 --min-api 28 --lib "$Sdk/platforms/$Platform/android.jar" --output "$build/dex" $classes
if ($LASTEXITCODE) { throw 'd8 failed' }
& "$JavaHome/bin/jar.exe" --create --file "$build/plugin.jar" --date '2026-01-01T00:00:00Z' -C "$build/dex" classes.dex
if ($LASTEXITCODE) { throw 'jar failed' }
& "$llvm/aarch64-linux-android28-clang++.cmd" -std=c++17 -Os -static-libstdc++ "$PSScriptRoot/worker-client.cpp" -o "$build/worker-client"
if ($LASTEXITCODE) { throw 'worker client build failed' }
& "$llvm/llvm-strip.exe" --strip-unneeded "$build/worker-client"
if ($LASTEXITCODE) { throw 'worker client strip failed' }
# Publish outputs only after both toolchains have succeeded.
Copy-Item -LiteralPath "$build/plugin.jar" -Destination "$PSScriptRoot/plugin.jar" -Force
Copy-Item -LiteralPath "$build/worker-client" -Destination "$PSScriptRoot/worker-client" -Force
Write-Output 'Built plugin.jar and worker-client; run package.py to refresh revision and hashes.'
