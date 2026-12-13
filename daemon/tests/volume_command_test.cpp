#include "assistant/volume_command.hpp"
#include "assistant/command_transcript_gate.hpp"
#include "assistant/short_music_command.hpp"
#include <cassert>
#include <iostream>
using namespace openstation;
using O=VolumeOperation;
void expect(const std::string& phrase,O op,int value=0,const std::string& names="алиса") {
    auto c=parse_volume_command(phrase,names);
    if(c.operation!=op||c.amount!=value) {
        std::cerr<<"Mismatch: "<<phrase<<" op="<<int(c.operation)<<" value="<<c.amount<<"\n";
        std::abort();
    }
}
std::string spoken(int n) {
    const char* small[]={"ноль","один","два","три","четыре","пять","шесть","семь","восемь","девять","десять","одиннадцать","двенадцать","тринадцать","четырнадцать","пятнадцать","шестнадцать","семнадцать","восемнадцать","девятнадцать"};
    const char* tens[]={"","","двадцать","тридцать","сорок","пятьдесят","шестьдесят","семьдесят","восемьдесят","девяносто"};
    if(n==100)return "сто";
    if(n<20)return small[n];
    return std::string(tens[n/10])+(n%10?" "+std::string(small[n%10]):"");
}
int main() {
    // Exhaust the full public percentage range in both ASR representations.
    for(int n=0;n<=100;++n)for(const auto& token:{std::to_string(n),spoken(n)}) {
        expect("Алиса, громкость "+token+" процентов.",O::Absolute,n);
        expect("поставь громкость на "+token+"%",O::Absolute,n);
        expect("а если громче на "+token+" процентов?",O::Relative,n);
        expect("тише на "+token+" процентов",O::Relative,-n);
        expect("уменьши громкость до "+token,O::Absolute,n);
    }
    expect("Алиса, громкость пятнадцать процентов.",O::Absolute,15);
    expect("А если громче на пятнадцать процентов?",O::Relative,15);
    expect("Алиса тише",O::Relative,-kVoiceVolumeStep);
    expect("сделай музыку потише",O::Relative,-kVoiceVolumeStep);
    expect("увеличь громкость",O::Relative,kVoiceVolumeStep);
    expect("снизь громкость до двадцати пяти процентов",O::Absolute,25);
    expect("Джарвис громкость 57%",O::Absolute,57,"джарвис");
    expect("Макс, пожалуйста, сделай громче на 7 процентов",O::Relative,7,"макс");
    expect("Jarvis громкость 15",O::Absolute,15,"джарвис");
    expect("громкость 100000000000000000000",O::Absolute,100);
    expect("громче на сто двадцать процентов",O::Relative,100);
    for(const auto* s:{"громкость 15 или 57","громкость 15 57","громкость -15","громкость −15","громкость - 15",
        "громкость 15.5%","громкость 15,5 процента","громкость полтора процента","тише на","громкость",
        "громкость на 15","громче 15","громкость двадцать тридцать","громкость на сколько-то процентов"}) expect(s,O::Clarify);
    for(const auto* s:{"Алиса стоп","Алиса расскажи сказку","пауза","дальше","продолжи","не делай громче",
        "скажи громкость пятнадцать","что значит громче","громкость 15 и поставь музыку","сделай голос тише",
        "увеличь громкость сабвуфера до 15","громкость телевизора 15","какая сейчас громкость",
        "сделай громкость в два раза тише","увеличь бас","добавь пятнадцать","поставь музыку",
        "установи громкость низкочастотного канала на 15","громкость в спальне пятнадцать процентов"})expect(s,O::None);
    expect("Алиса громкость 15",O::None,0,"макс");
    auto absolute=volume_command_args(parse_volume_command("громкость 15","алиса"));
    assert(absolute.get("percent")->as_int()==15&&!absolute.get("deltaPercent"));
    auto relative=volume_command_args(parse_volume_command("громче на 15","алиса"));
    assert(relative.get("deltaPercent")->as_int()==15&&!relative.get("percent"));
    // Reproduce the reported race: speculative 57 must stay queued until final
    // transcript 15; streaming partial numbers must not execute a second command.
    CommandTranscriptGate gate;live::LiveEvent e;e.kind=live::LiveEvent::Kind::ToolCalls;
    live::ToolCall call;call.name="set_volume";call.args=absolute;call.args["percent"]=json::Value::make_int(57);e.calls.push_back(call);
    assert(gate.stash(e,100));assert(!gate.ready(true,200));
    e={};e.kind=live::LiveEvent::Kind::UserTextDelta;e.text="Алиса громкость пять";gate.input(e,300);assert(!gate.ready(true,400));
    e.text="Алиса громкость пятнадцать процентов";e.user_text_final=true;gate.input(e,500);
    assert(gate.ready(true,500));assert(parse_volume_command(gate.text,"алиса").amount==15);
    gate.held.clear();gate.resolved=true;assert(gate.held.empty());
    gate.reset();e={};e.kind=live::LiveEvent::Kind::UserTextDelta;e.text="Джарвис громче на ";gate.input(e,600);
    e.text="двадцать пять процентов";e.user_text_finished=true;gate.input(e,650);
    assert(gate.ready(false,650));expect(gate.text,O::Relative,25,"джарвис");
    assert(short_voice_stop("Макс стоп","макс"));
    assert(short_music_command("Алиса дальше","алиса")==ShortMusicCommand::Next);
    std::cout<<"PASS numeric/spoken 0..100, relative/absolute, unsafe inputs, names and transcript ordering\n";
}
