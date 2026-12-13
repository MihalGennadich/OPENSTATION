#pragma once
#include "assistant/wake_recovery_policy.hpp"
#include "utils/json_min.hpp"
#include <algorithm>
#include <cctype>
#include <sstream>
#include <string>
#include <vector>

namespace openstation {
enum class VolumeOperation { None, Absolute, Relative, Clarify };
struct VolumeCommand {
    VolumeOperation operation = VolumeOperation::None;
    int amount = 0;
};
inline constexpr int kVoiceVolumeStep = 4;

// KWS normalization discards digits. Preserve complete numeric tokens here,
// including unsupported signs/fractions so they cannot become a different integer.
inline std::string normalize_volume_phrase(const std::string& raw) {
    SentencePieceTokenizer tokenizer;
    std::string out, words;
    auto add = [&](const std::string& s) { if (!s.empty()) { if (!out.empty()) out += ' '; out += s; } };
    auto flush = [&] { add(tokenizer.normalize_spoken_phrase(words)); words.clear(); };
    auto digit = [](char c) { return c >= '0' && c <= '9'; };
    for (size_t i = 0; i < raw.size();) {
        if (digit(raw[i]) || ((raw[i]=='-' || raw[i]=='+') && i+1<raw.size() && digit(raw[i+1]))) {
            flush(); const size_t start=i++;
            while (i<raw.size() && (digit(raw[i]) ||
                   ((raw[i]=='.' || raw[i]==',') && i+1<raw.size() && digit(raw[i+1])))) ++i;
            add(raw.substr(start,i-start));
        } else if(raw[i]=='-' || raw.compare(i,3,"−")==0 || raw.compare(i,3,"–")==0) {
            words += " минус "; i += raw[i]=='-'?1:3;
        } else if (raw[i]=='%') { words += " процентов "; ++i; }
        else words += raw[i++];
    }
    flush(); return out;
}
inline int volume_number_word(const std::string& word) {
    static const std::pair<const char*,int> numbers[] = {
        {"ноль",0},{"нуль",0},{"нуля",0},
        {"один",1},{"одна",1},{"одну",1},{"одного",1},{"одной",1},
        {"два",2},{"две",2},{"двух",2},{"три",3},{"трех",3},
        {"четыре",4},{"четырех",4},{"пять",5},{"пяти",5},
        {"шесть",6},{"шести",6},{"семь",7},{"семи",7},{"восемь",8},{"восьми",8},
        {"девять",9},{"девяти",9},{"десять",10},{"десяти",10},
        {"одиннадцать",11},{"одиннадцати",11},{"двенадцать",12},{"двенадцати",12},
        {"тринадцать",13},{"тринадцати",13},{"четырнадцать",14},{"четырнадцати",14},
        {"пятнадцать",15},{"пятнадцати",15},{"шестнадцать",16},{"шестнадцати",16},
        {"семнадцать",17},{"семнадцати",17},{"восемнадцать",18},{"восемнадцати",18},
        {"девятнадцать",19},{"девятнадцати",19},{"двадцать",20},{"двадцати",20},
        {"тридцать",30},{"тридцати",30},{"сорок",40},{"сорока",40},
        {"пятьдесят",50},{"пятидесяти",50},{"шестьдесят",60},{"шестидесяти",60},
        {"семьдесят",70},{"семидесяти",70},{"восемьдесят",80},{"восьмидесяти",80},
        {"девяносто",90},{"девяноста",90},{"сто",100},{"ста",100},
        {"двести",200},{"триста",300},{"четыреста",400},{"пятьсот",500},
        {"шестьсот",600},{"семьсот",700},{"восемьсот",800},{"девятьсот",900}
    };
    for (const auto& item:numbers) if(word==item.first) return item.second;
    return -1;
}
inline bool parse_volume_number(const std::vector<std::string>& words, int& number) {
    if(words.empty()) return false;
    if(words.size()==1 && !words[0].empty() && std::all_of(words[0].begin(),words[0].end(),[](char c){return c>='0'&&c<='9';})) {
        number=0;
        for(char c:words[0]) number=std::min(1000,number*10+c-'0');
        return true;
    }
    size_t i=0;number=0;
    int n=volume_number_word(words[i]);
    if(n>=100){number=n;if(++i==words.size())return true;n=volume_number_word(words[i]);}
    if(n<0 || n>=100)return false;
    number+=n;++i;
    if(n>=20 && n%10==0 && i<words.size()){
        n=volume_number_word(words[i]);if(n<1||n>9)return false;
        number+=n;++i;
    }
    return i==words.size();
}
inline VolumeCommand parse_volume_command(const std::string& raw,const std::string& names) {
    auto text=normalize_volume_phrase(raw);
    const auto name=recovery_wake_prefix(text,names);
    if(!name.empty()) text=text.size()==name.size()?"":text.substr(name.size()+1);
    std::vector<std::string> w;std::istringstream input(text);std::string word;
    while(input>>word)w.push_back(word);
    if(w.empty())return {};
    // Keep compound requests, stage-specific adjustments, questions and quoted
    // speech on the existing general tool path. Never execute only half a request.
    for(const auto& t:w) if(t=="не"||t=="потом"||t=="затем"||t=="и"||t=="скажи"||t=="расскажи"||
        t=="голоса"||t=="голос"||t=="бас"||t=="баса"||t=="сабвуфера"||t=="наушников"||
        t=="динамика"||t=="динамиков"||t=="телевизора"||t=="эквалайзер"||t=="какая"||t=="почему")return {};
    if(w.size()>1&&w[0]=="громкость"&&(w[1]=="сколько"||w[1]=="сейчас"))return {};
    auto pop=[&]{w.erase(w.begin());};
    if(w.front()=="пожалуйста")pop();
    if(!w.empty()&&w.back()=="пожалуйста")w.pop_back();
    if(!w.empty()&&w.front()=="а")pop();
    if(!w.empty()&&w.front()=="если")pop();
    if(w.empty())return {};
    int direction=0;bool verb=false,set=false,noun=false;
    if(w.front()=="сделай"||w.front()=="сделать"||w.front()=="поставь"||w.front()=="установи"||w.front()=="выстави") {verb=true;set=true;pop();}
    else if(w.front()=="увеличь"||w.front()=="прибавь"||w.front()=="добавь"||w.front()=="подними") {verb=true;direction=1;pop();}
    else if(w.front()=="уменьши"||w.front()=="убавь"||w.front()=="сбавь"||w.front()=="снизь"||w.front()=="понизь") {verb=true;direction=-1;pop();}
    if(!w.empty()&&(w.front()=="громкость"||w.front()=="звук")){noun=true;pop();}
    bool music=false;
    if(!w.empty()&&set&&(w.front()=="музыку"||w.front()=="колонку")){music=true;pop();}
    if(!w.empty()&&(w.front()=="громче"||w.front()=="погромче"||w.front()=="тише"||w.front()=="потише")) {
        int d=(w.front()=="громче"||w.front()=="погромче")?1:-1;
        if(direction&&direction!=d)return {VolumeOperation::Clarify};
        direction=d;pop();
    } else if(music)return {};
    if(!noun&&!w.empty()&&(w.front()=="громкость"||w.front()=="звук")){noun=true;pop();}
    if(!noun&&!direction)return {};
    // A bare "добавь/убавь" without volume context is not a volume command.
    if(verb&&!noun&&!music&&text.find("громче")==std::string::npos&&text.find("тише")==std::string::npos)return {};
    if(w.empty())return direction?VolumeCommand{VolumeOperation::Relative,direction*kVoiceVolumeStep}:VolumeCommand{VolumeOperation::Clarify};
    // Multipliers and other non-percentage controls retain the general tool path.
    if(w.front()=="в" || w.front()=="наполовину" || w.front()=="максимум" || w.front()=="минимум")return {};
    bool to=false,by=false;
    if(w.front()=="до"){to=true;pop();}
    else if(w.front()=="на"){by=true;pop();}
    if(!w.empty()&&(w.back()=="процент"||w.back()=="процента"||w.back()=="процентов"))w.pop_back();
    if(!w.empty()&&w.back()=="пунктов")w.pop_back();
    if(!w.empty()&&w.back()=="процентных")w.pop_back();
    int amount=0;
    if(!parse_volume_number(w,amount)) {
        // Only quantity ambiguities belong here. Unmatched descriptive clauses
        // (e.g. another output device) must retain the general assistant path.
        for(const auto& t:w) {
            const bool numeric=!t.empty() && (std::isdigit(static_cast<unsigned char>(t[0]))||t[0]=='-'||t[0]=='+');
            if(!numeric && volume_number_word(t)<0 && t!="или" && t!="либо" && t!="минус" && t!="плюс" &&
               t!="полтора" && t!="половина" && t!="с" && t!="половиной" && t!="целых" && t!="десятых" &&
               t!="сотых" && t!="сколько" && t!="то" && t!="примерно" && t!="около" && t!="от" && t!="до")return {};
        }
        return {VolumeOperation::Clarify};
    }
    if(direction&&!to&&!by)return {VolumeOperation::Clarify};
    if(by&&!direction&&!set)return {VolumeOperation::Clarify};
    amount=std::clamp(amount,0,100);
    return direction&&!to?VolumeCommand{VolumeOperation::Relative,direction*amount}:VolumeCommand{VolumeOperation::Absolute,amount};
}
inline json::Value volume_command_args(const VolumeCommand& command) {
    auto args=json::Value::make_obj();
    if(command.operation==VolumeOperation::Absolute) args["percent"]=json::Value::make_int(command.amount);
    if(command.operation==VolumeOperation::Relative) args["deltaPercent"]=json::Value::make_int(command.amount);
    return args;
}
} // namespace openstation
