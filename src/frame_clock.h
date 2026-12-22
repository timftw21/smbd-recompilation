#pragma once
#include <chrono>
#include <cstdint>

namespace smbd {
struct PresentationPacing {
    unsigned rate;
    bool display_driven;
};
inline PresentationPacing presentation_pacing(unsigned limit,bool vsync,bool drawable,float refresh) {
    if(!vsync || !(refresh>=30)) return {limit,false};
    const auto display=static_cast<unsigned>(refresh+0.5f);
    if(limit && limit<display) return {limit,false};
    return {display,drawable};
}

// Independent absolute deadlines, carrying fractional nanoseconds at rates
// such as 60/144 Hz. Fixed rule ticks keep their deadlines; native scene
// rendering can discard overdue display slots while retaining elapsed time.
class FrameClock {
public:
    using Clock=std::chrono::steady_clock;
    using Time=Clock::time_point;
    bool due(unsigned rate,Time now) {
        if(!started_ || rate!=rate_) {rate_=rate;next_=now;remainder_=0;started_=true;}
        return !rate_ || now>=next_;
    }
    void advance(Time now) {
        if(!rate_) {next_=now;return;}
        remainder_+=1000000000U%rate_;
        next_+=std::chrono::nanoseconds(1000000000U/rate_+remainder_/rate_);
        remainder_%=rate_;
    }
    void skip_missed(Time now) {
        if(rate_ && next_<=now) {next_=now;remainder_=0;advance(now);}
    }
    Time next() const {return next_;}
    // Keep ordinary overdue ticks, but do not replay a long stall such as a
    // window drag at high speed. The original simply waits for the next frame.
    static constexpr unsigned backlog_ticks=6; // 0.1 seconds of 60 Hz rules.
    void limit_backlog(Time now) {
        const auto limit=std::chrono::nanoseconds(backlog_ticks*1000000000ULL/60);
        if(rate_ && now-next_>limit) {next_=now-limit;remainder_=0;}
    }
    void discard_overrun(Time now) {
        if(rate_ && now-next_>std::chrono::nanoseconds(1000000000U/rate_)) {next_=now;remainder_=0;}
    }
private:
    unsigned rate_=0,remainder_=0;
    Time next_{};
    bool started_=false;
};
}
