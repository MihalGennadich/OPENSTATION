// Offline runtime/ABI probe. Never opens a microphone, speaker, network or assistant.
#include "sherpa_onnx/c-api.h"
#include "assistant/wake_word_tokens.hpp"
#include <algorithm>
#include <cassert>
#include <chrono>
#include <cstdio>
#include <fstream>
#include <sstream>
#include <string>
#include <vector>

int main(int argc, char** argv) {
    if (argc != 4 && argc != 6 && argc != 7) return 2;
    const float threshold=argc>=6?std::stof(argv[4]):.12f;
    const float boost=argc>=6?std::stof(argv[5]):1.5f;
    const bool kws_only=argc==7 && std::string(argv[6])=="kws-only";
    const std::string dir=argv[1], enc=dir+"/encoder.int8.onnx", dec=dir+"/decoder.onnx", join=dir+"/joiner.int8.onnx", tokens=dir+"/tokens.txt";
    std::printf("VERSION\t%s\n",SherpaOnnxGetVersionStr());
    std::printf("PARAMS\t%.9f\t%.9f\n",threshold,boost);
    openstation::SentencePieceTokenizer tokenizer;
    assert(tokenizer.load_tokens_file(tokens));
    SherpaOnnxOnlineModelConfig model{};
    model.transducer.encoder=enc.c_str();model.transducer.decoder=dec.c_str();model.transducer.joiner=join.c_str();model.tokens=tokens.c_str();model.num_threads=1;model.provider="cpu";
    SherpaOnnxOnlineRecognizerConfig asr_cfg{};
    asr_cfg.feat_config.sample_rate=16000;asr_cfg.feat_config.feature_dim=80;asr_cfg.model_config=model;asr_cfg.model_config.num_threads=2;asr_cfg.decoding_method="greedy_search";
    const auto* asr=kws_only?nullptr:SherpaOnnxCreateOnlineRecognizer(&asr_cfg);assert(kws_only || asr);
    SherpaOnnxVadModelConfig vcfg{};
    vcfg.silero_vad.model=argv[2];vcfg.silero_vad.threshold=.12f;vcfg.silero_vad.min_silence_duration=.45f;vcfg.silero_vad.min_speech_duration=.04f;vcfg.silero_vad.window_size=512;vcfg.silero_vad.max_speech_duration=15;vcfg.sample_rate=16000;vcfg.num_threads=1;vcfg.provider="cpu";
    const auto* vad=SherpaOnnxCreateVoiceActivityDetector(&vcfg,6);assert(vad);
    std::ifstream manifest(argv[3]);assert(manifest);std::string line;
    const SherpaOnnxKeywordSpotter* kws=nullptr;std::string current;
    int rows=0;
    while(std::getline(manifest,line)) {
        std::istringstream input(line);std::string id,name,path;
        std::getline(input,id,'\t');std::getline(input,name,'\t');std::getline(input,path);
        assert(!id.empty() && !name.empty() && !path.empty());
        if(name!=current) {
            if(kws)SherpaOnnxDestroyKeywordSpotter(kws);
            const auto kw=tokenizer.format_keywords_buf(name);
            SherpaOnnxKeywordSpotterConfig cfg{};cfg.feat_config.sample_rate=16000;cfg.feat_config.feature_dim=80;cfg.model_config=model;cfg.max_active_paths=4;cfg.num_trailing_blanks=1;cfg.keywords_score=boost;cfg.keywords_threshold=threshold;cfg.keywords_buf=kw.c_str();cfg.keywords_buf_size=kw.size();
            kws=SherpaOnnxCreateKeywordSpotter(&cfg);assert(kws);current=name;
        }
        const auto* wav=SherpaOnnxReadWave(path.c_str());assert(wav && wav->sample_rate==16000);
        std::vector<float> pcm(8000,0);pcm.insert(pcm.end(),wav->samples,wav->samples+wav->num_samples);pcm.resize(pcm.size()+16000,0);
        const auto* stream=SherpaOnnxCreateKeywordStream(kws);assert(stream);
        const auto* as=kws_only?nullptr:SherpaOnnxCreateOnlineStream(asr);assert(kws_only || as);
        SherpaOnnxVoiceActivityDetectorReset(vad);bool speech=false;int hits=0,first=-1;
        const auto start=std::chrono::steady_clock::now();
        for(size_t off=0;off<pcm.size();off+=512) {
            const auto count=std::min<size_t>(512,pcm.size()-off);
            SherpaOnnxOnlineStreamAcceptWaveform(stream,16000,pcm.data()+off,count);
            if(as)SherpaOnnxOnlineStreamAcceptWaveform(as,16000,pcm.data()+off,count);
            if(count==512)SherpaOnnxVoiceActivityDetectorAcceptWaveform(vad,pcm.data()+off,count);
            speech=speech || SherpaOnnxVoiceActivityDetectorDetected(vad);
            while(SherpaOnnxIsKeywordStreamReady(kws,stream)) {
                SherpaOnnxDecodeKeywordStream(kws,stream);
                const auto* r=SherpaOnnxGetKeywordResult(kws,stream);
                if(r && r->keyword && r->keyword[0]) {++hits;if(first<0)first=(off+count)/16-500;SherpaOnnxResetKeywordStream(kws,stream);}
                if(r)SherpaOnnxDestroyKeywordResult(r);
            }
            while(as && SherpaOnnxIsOnlineStreamReady(asr,as))SherpaOnnxDecodeOnlineStream(asr,as);
        }
        if(as)SherpaOnnxOnlineStreamInputFinished(as);
        while(as && SherpaOnnxIsOnlineStreamReady(asr,as))SherpaOnnxDecodeOnlineStream(asr,as);
        const auto* result=as?SherpaOnnxGetOnlineStreamResult(asr,as):nullptr;
        assert(kws_only || (result && result->text));
        const auto elapsed=std::chrono::duration_cast<std::chrono::milliseconds>(std::chrono::steady_clock::now()-start).count();
        std::printf("ROW\t%s\t%s\t%d\t%d\t%d\t%lld\t%s\n",id.c_str(),name.c_str(),hits,first,speech?1:0,(long long)elapsed,result?result->text:"");std::fflush(stdout);
        if(result)SherpaOnnxDestroyOnlineRecognizerResult(result);if(as)SherpaOnnxDestroyOnlineStream(as);SherpaOnnxDestroyOnlineStream(stream);SherpaOnnxFreeWave(wav);++rows;
    }
    if(kws)SherpaOnnxDestroyKeywordSpotter(kws);
    if(asr)SherpaOnnxDestroyOnlineRecognizer(asr);SherpaOnnxDestroyVoiceActivityDetector(vad);
    std::printf("PASS\t%d offline fixtures\n",rows);
    return rows ? 0 : 3;
}
