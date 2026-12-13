#!/usr/bin/env python3
"""Build the standalone AirPlay volume bridge and run its host regression tests."""
import argparse
from pathlib import Path
import subprocess
import os
import hashlib

p=argparse.ArgumentParser()
p.add_argument('--sdk',type=Path,default=os.environ.get('ANDROID_SDK_ROOT'))
p.add_argument('--jdk',type=Path,default=os.environ.get('JAVA_HOME'))
p.add_argument('--platform',default='android-34')
p.add_argument('--build-tools',default='35.0.0')
p.add_argument('--output',type=Path,default=Path('build/airplay-volume-bridge'))
a=p.parse_args()
if not a.sdk or not a.jdk:p.error('Set ANDROID_SDK_ROOT and JAVA_HOME or pass --sdk and --jdk')
root=Path(__file__).resolve().parent
ext='.exe' if os.name=='nt' else ''
java=a.jdk/'bin'/('java'+ext);javac=a.jdk/'bin'/('javac'+ext);jar=a.jdk/'bin'/('jar'+ext)
android=a.sdk/'platforms'/a.platform/'android.jar'
d8=a.sdk/'build-tools'/a.build_tools/'lib/d8.jar'
for file in (java,javac,jar,android,d8):
 if not file.is_file():p.error(f'Missing build input: {file}')
out=a.output.resolve()
for name in ('classes','dex','tests'):(out/name).mkdir(parents=True,exist_ok=True)
def run(args):subprocess.run([str(x) for x in args],check=True)
run([javac,'-d',out/'tests',root/'src/VolumeProtocol.java',root/'src/SampledAudio.java',root/'tests/SampledAudioTest.java'])
run([java,'-cp',out/'tests','SampledAudioTest'])
run([javac,'-d',out/'tests',root/'src/VolumeDiagnostics.java',root/'tests/VolumeDiagnosticsTest.java',root/'tests/VolumeJournalTest.java'])
run([java,'-cp',out/'tests','VolumeDiagnosticsTest'])
run([java,'-cp',out/'tests','ya.station.airplay.volume.VolumeJournalTest'])
run([javac,'-encoding','UTF-8','-source','8','-target','8','-classpath',android,'-d',out/'classes',*sorted((root/'src').glob('*.java'))])
run([java,'-cp',d8,'com.android.tools.r8.D8','--min-api','28','--lib',android,'--output',out/'dex',*sorted((out/'classes').rglob('*.class'))])
run([jar,'--create','--file',out/'volume-bridge.jar','--date','2026-01-01T00:00:00Z','-C',out/'dex','classes.dex'])
digest=hashlib.sha256((out/'volume-bridge.jar').read_bytes()).hexdigest()
print(digest,'volume-bridge.jar')
