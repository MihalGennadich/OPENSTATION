#include "assistant/wake_word.hpp"
#include "assistant/wake_interrupt_policy.hpp"
#include <cassert>
#include <chrono>
#include <cstdio>
#include <fstream>
#include <iterator>
#include <thread>
#include <future>
using namespace openstation;
using namespace std::chrono_literals;
std::vector<int16_t> read(const std::string& path) {
    std::ifstream in(path,std::ios::binary);assert(in);
    std::vector<char> b{std::istreambuf_iterator<char>(in),{}};
    std::vector<int16_t> pcm(4096,0);
    for(size_t i=0;i+1<b.size();i+=2)pcm.push_back(static_cast<int16_t>(static_cast<unsigned char>(b[i])|(static_cast<unsigned char>(b[i+1])<<8)));
    return pcm;
}
int main(int argc,char** argv) {
    if(argc!=2)return 2;
    struct Case {const char* id;const char* name;bool want;};
    const Case cases[]={
      {"alice","алиса",true},{"alice_story","алиса",true},{"alice_math","алиса",true},{"alice_stop","алиса",true},
      {"even_if","алиса",false},{"leaving","алиса",false},{"forest","алиса",false},
      {"ordinary","алиса",false},{"later_name","алиса",false},
      {"jarvis","джарвис",true},{"jarvis_story","джарвис",true},{"jarvis_stop","джарвис",true}
    };
    WakeWordEngine e;int failed=0;std::string name;std::atomic<int> callbacks{0};
    for(const auto& c:cases) {
        if(name!=c.name) {
            WakeWordSettings s;s.keywords=c.name;s.score=.5f;s.threshold=1.f/3;s.mic_sensitivity=100;
            s.stop_keywords=with_voice_stop_keywords("",100);
            e.start(s,[&](const std::string&){++callbacks;});name=c.name;
            for(int i=0;i<300&&!e.is_ready();++i)std::this_thread::sleep_for(100ms);
            assert(e.is_ready());
        }
        const auto pcm=read(std::string(argv[1])+"/"+c.id+".pcm");
        auto start=std::chrono::steady_clock::now();
        const bool ok=e.confirm_recovery(pcm,c.name);
        const auto ms=std::chrono::duration_cast<std::chrono::milliseconds>(std::chrono::steady_clock::now()-start).count();
        const bool pass=ok==c.want;failed+=!pass;
        std::printf("CASE %s want=%d got=%d ms=%lld %s\n",c.id,c.want,ok,(long long)ms,pass?"PASS":"FAIL");std::fflush(stdout);
    }
    assert(callbacks==0); // Verification must never trigger the primary callback.
    auto pcm=read(std::string(argv[1])+"/jarvis_story.pcm");
    e.set_paused(true);assert(!e.confirm_recovery(pcm,"джарвис"));e.set_paused(false);
    // A name from the old setting and a running response cannot activate recovery.
    assert(!e.confirm_recovery(pcm,"алиса"));
    e.feed_audio_16k(nullptr,0,50,true);
    assert(!e.confirm_recovery(pcm,"джарвис"));
    e.feed_audio_16k(nullptr,0,50,false);
    // Keep the live microphone queue running during verification. A replay must
    // not accumulate a backlog or emit a primary callback from recorded audio.
    std::atomic<bool> feed{true};
    std::thread microphone([&] {
        const int16_t silence[512]{};
        while(feed) { e.feed_audio_16k(silence,512,50,false);std::this_thread::sleep_for(32ms); }
    });
    assert(e.confirm_recovery(pcm,"джарвис"));
    feed=false;microphone.join();
    assert(e.get_status_json().get("queueOverflows")->as_i64()==0);
    // Starting playback cancels an already queued replay; interruption keeps
    // using the live recognizer instead of waiting for recovery's deadline.
    auto playing=std::async(std::launch::async,[&]{return e.confirm_recovery(std::vector<int16_t>(96000,0),"джарвис");});
    std::this_thread::sleep_for(10ms);e.feed_audio_16k(nullptr,0,50,true);
    auto cancel_started=std::chrono::steady_clock::now();
    assert(!playing.get());
    const auto cancelled_ms=std::chrono::duration_cast<std::chrono::milliseconds>(std::chrono::steady_clock::now()-cancel_started).count();
    std::printf("CANCEL playback ms=%lld\n",(long long)cancelled_ms);std::fflush(stdout);
    assert(cancelled_ms<500);e.feed_audio_16k(nullptr,0,50,false);
    auto pending=std::async(std::launch::async,[&]{return e.confirm_recovery(std::vector<int16_t>(96000,0),"джарвис");});
    std::this_thread::sleep_for(10ms);e.stop();assert(!pending.get());
    std::printf("RESULT failures=%d callbacks=%d\n",failed,callbacks.load());
    return failed?1:0;
}
