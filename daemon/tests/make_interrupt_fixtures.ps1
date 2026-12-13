$ErrorActionPreference = 'Stop'
Add-Type -AssemblyName System.Speech
$fixtureRoot = Join-Path $PSScriptRoot 'fixtures'
$null = New-Item -ItemType Directory -Path $fixtureRoot -Force
$voice = New-Object System.Speech.Synthesis.SpeechSynthesizer
$voice.SelectVoice('Microsoft Irina Desktop')
$format = New-Object System.Speech.AudioFormat.SpeechAudioFormatInfo(16000, [System.Speech.AudioFormat.AudioBitsPerSample]::Sixteen, [System.Speech.AudioFormat.AudioChannel]::Mono)
$phrases = @(
    @{id='alice'; text='Алиса.'},
    @{id='alice_stop'; text='Алиса, стоп.'},
    @{id='alice_music'; text='Алиса, включи музыку.'},
    @{id='jarvis'; text='Джарвис.'},
    @{id='jarvis_stop'; text='Джарвис, стоп.'},
    @{id='jarvis_music'; text='Джарвис, включи музыку.'},
    @{id='stop'; text='Стоп.'},
    @{id='quiet'; text='Замолчи.'},
    @{id='enough'; text='Хватит.'}
)
try {
    foreach ($phrase in $phrases) {
        $voice.SetOutputToWaveFile((Join-Path $fixtureRoot ($phrase.id + '.wav')), $format)
        $voice.Speak($phrase.text)
        $voice.SetOutputToNull()
    }
} finally { $voice.Dispose() }
@'
import pathlib,sys,wave
root=pathlib.Path(sys.argv[1])
for path in root.glob('*.wav'):
    with wave.open(str(path),'rb') as audio:
        assert (audio.getframerate(),audio.getnchannels(),audio.getsampwidth()) == (16000,1,2)
        path.with_suffix('.pcm').write_bytes(audio.readframes(audio.getnframes()))
'@ | python - $fixtureRoot
if ($LASTEXITCODE -ne 0) { throw 'PCM conversion failed' }
Write-Output 'Created nine speech fixtures without playback.'
