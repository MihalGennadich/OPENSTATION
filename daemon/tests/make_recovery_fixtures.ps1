$ErrorActionPreference = 'Stop'
Add-Type -AssemblyName System.Speech
$target = Join-Path $PSScriptRoot 'recovery-fixtures'
$null = New-Item -ItemType Directory -Path $target -Force
$voice = New-Object System.Speech.Synthesis.SpeechSynthesizer
$voice.SelectVoice('Microsoft Irina Desktop')
$format = New-Object System.Speech.AudioFormat.SpeechAudioFormatInfo(16000, [System.Speech.AudioFormat.AudioBitsPerSample]::Sixteen, [System.Speech.AudioFormat.AudioChannel]::Mono)
$phrases = @(
 @{id='alice';text='Алиса'},
 @{id='alice_story';text='Алиса расскажи сказку'},
 @{id='alice_math';text='Алиса сколько будет два плюс два'},
 @{id='alice_stop';text='Алиса стоп'},
 @{id='jarvis';text='Джарвис'},
 @{id='jarvis_story';text='Джарвис расскажи сказку'},
 @{id='jarvis_stop';text='Джарвис стоп'},
 @{id='even_if';text='Даже если теперь у меня такие уколы человек реально по причине здоровья не может сам'},
 @{id='leaving';text='Пойдёшь ладненько всё я пошёл тогда давай пока'},
 @{id='forest';text='А леса вокруг деревни были очень густыми'},
 @{id='ordinary';text='Деньги можно считать а потом продолжить разговор'},
 @{id='later_name';text='В этом длинном фильме главную героиню зовут Алиса и она отправилась в путешествие'}
)
try {
 foreach ($phrase in $phrases) {
  $voice.SetOutputToWaveFile((Join-Path $target ($phrase.id + '.wav')), $format)
  $voice.Speak($phrase.text)
  $voice.SetOutputToNull()
 }
} finally {$voice.Dispose()}
Write-Output 'Synthesized 12 fixtures without playback.'

python -c "import pathlib,wave; p=pathlib.Path(r'$target'); files=list(p.glob('*.wav')); assert len(files)==12; [(f.with_suffix('.pcm').write_bytes(wave.open(str(f),'rb').readframes(10000000))) for f in files]"
if ($LASTEXITCODE -ne 0) { throw 'PCM fixture conversion failed' }
