"""Replay live speech envelopes against the dinosaur's five commanded axes."""
from pathlib import Path
import unittest

import test_wzh_fluent_motion as fluent_motion


ROOT = Path(__file__).resolve().parents[2]
HEADER = ROOT / 'main/boards/wzh_dinosaur/dinosaur_speech_motion.h'


class DinosaurSpeechMotionTest(unittest.TestCase):
    def run_motion(self, program):
        fluent_motion.WzhFluentMotionTest.run_cpp(self, f'#include "{HEADER}"\n' + program)

    def test_short_utterance_moves_immediately_and_releases_without_a_step(self):
        self.run_motion(r'''
#include <cassert>
using wzh::SpeechIntent;
using wzh_dino::SpeechMotion;
int main() {
    SpeechMotion motion;
    using Pose = std::array<float, 5>;
    assert(motion.Update(980, 0.f, 0.f, SpeechIntent::kJoy) == Pose{});
    assert(!motion.active());

    // First real 60 ms PCM callback for a .12 mean level through AudioService.
    const auto first = motion.Update(1000, .0576f, .1698f, SpeechIntent::kNeutral);
    auto pose = motion.Update(1020, .0576f, .1698f, SpeechIntent::kNeutral);
    assert(motion.active() && first[0] < -.15f && first[3] > .15f);
    assert(pose[0] < -.7f && pose[3] > .7f);
    pose = motion.Update(1040, .0576f, .1698f, SpeechIntent::kNeutral);

    for (uint32_t now = 1060; now <= 1760; now += 20) {
        const auto previous = pose;
        pose = motion.Update(now, 0.f, 0.f, SpeechIntent::kNeutral);
        for (unsigned axis = 0; axis < pose.size(); ++axis)
            assert(std::abs(pose[axis] - previous[axis]) <= 2.55f);
        if (now == 1080)
            assert(motion.active() && pose[3] > .5f);
    }
    assert(!motion.active() && pose == Pose{});
}
''')

    def test_reply_lifts_sweeps_then_holds_its_gaze_while_tail_returns(self):
        self.run_motion(r'''
#include <cassert>
using wzh::SpeechIntent;
using wzh_dino::SpeechMotion;
int main() {
    SpeechMotion normal, soft, sleepy, listening;
    std::array<float,5> pose{},quiet{},rest{},listen{},previous{},last_travel{};
    float held_yaw=0.f, tail_start=0.f;
    for(unsigned t=0;t<3440;t+=20) {
        previous=pose;
        const float level=t%120 < 60 ? .11f : .23f;
        pose=normal.Update(t,level,0,SpeechIntent::kNeutral);
        quiet=soft.Update(t,.045f,0,SpeechIntent::kNeutral);
        rest=sleepy.Update(t,level,0,SpeechIntent::kSleep);
        listen=listening.Update(t,.12f,0,SpeechIntent::kNeutral,true);
        for(unsigned axis=0;axis<5;++axis) {
            const float travel=pose[axis]-previous[axis];
            assert(std::abs(travel)<=2.51f);
            assert(std::abs(travel-last_travel[axis])<.75f);
            last_travel[axis]=travel;
        }
        if(t==600) {
            assert(pose[0]<-50 && pose[3]>49 && pose[4]<-38);
            assert(quiet[0]<-49 && quiet[3]>46 && quiet[4]<-37);
            assert(std::abs(rest[0])<18 && std::abs(rest[4])<28);
            assert(std::abs(listen[0])<8 && listen[4]==0);
        }
        if(t==1940) {
            assert(pose[2]>40 && pose[4]>52);
            held_yaw=pose[2];tail_start=pose[4];
        }
        if(t==3040) {
            assert(std::abs(pose[2]-held_yaw)<.2f);
            assert(tail_start-pose[4]>96 && pose[0]>-18);
        }
    }
    for(unsigned t=3440;t<4700;t+=20)
        pose=normal.Update(t,0,0,SpeechIntent::kNeutral);
    assert(!normal.active() && pose==decltype(pose){});
}
''')

    def test_continuous_greeting_and_story_hold_the_gaze_through_different_tail_sweeps(self):
        self.run_motion(r'''
#include <cassert>
using wzh::SpeechIntent;
int main(){
    wzh_dino::SpeechMotion greeting, story;
    std::array<float,5> earlier_g{},earlier_s{};
    for(unsigned t=0;t<=8700;t+=20){
        const auto g=greeting.Update(t,.22f,0,SpeechIntent::kGreeting);
        const auto s=story.Update(t,.22f,0,SpeechIntent::kStory);
        if(t==4900){
            assert(g[0]<-50&&s[0]>-20&&g[3]-s[3]>35);
            earlier_g=g;earlier_s=s;
        }
        if(t==5900){
            assert(std::abs(g[2]-earlier_g[2])<1&&std::abs(s[2]-earlier_s[2])<1);
            assert(earlier_g[4]-g[4]>75&&s[4]-earlier_s[4]>75);
        }
        if(t==8660)assert(g[0]>-25&&s[0]<-40);
    }
}
''')

    def test_each_group_of_replies_uses_four_openings_without_adjacent_repeats(self):
        self.run_motion(r'''
#include <cassert>
#include <set>
using wzh::SpeechIntent;
int main() {
    wzh_dino::SpeechMotion motion;
    int previous=-1;
    for(int group=0;group<12;++group) {
        std::set<int> openings;
        for(int turn=1;turn<=4;++turn) {
            int id=group*4+turn;
            motion.Reset();
            motion.BeginReply(id, uint32_t(id*173));
            std::array<float,5> p{};
            for(unsigned t=0;t<=540;t+=20) {
                motion.BeginReply(id, 0); // Additional packets belong to this reply.
                p=motion.Update(t,.2f,0,SpeechIntent::kNeutral);
            }
            const int signature=std::lround(p[0]);
            assert(signature!=previous);
            openings.insert(signature);
            previous=signature;
        }
        assert(openings.size()==4);
    }
    wzh_dino::SpeechMotion stressed, flat;
    for(unsigned t=0;t<=720;t+=20) {
        const auto a=stressed.Update(t,t>=600?.28f:.08f,0,SpeechIntent::kNeutral);
        const auto b=flat.Update(t,.08f,0,SpeechIntent::kNeutral);
        if(t<600) assert(a==b);
        if(t==720) assert(a[0]<b[0]-2.f && a[3]>b[3]+2.f && a[2]==b[2]);
    }
}
''')

    def test_onsets_are_latched_and_a_long_pause_never_jumps_to_the_target(self):
        self.run_motion(r'''
#include <cassert>
#include <limits>
using wzh::SpeechIntent;
using wzh_dino::SpeechMotion;
int main() {
    SpeechMotion one, held, rapid;
    constexpr auto joy = SpeechIntent::kJoy;
    for (uint32_t now = 1000; now <= 1280; now += 20) {
        const auto expected = one.Update(now, .2f, now == 1000 ? .7f : 0.f, joy);
        // The same callback value persists across several 20 ms motion ticks.
        assert(held.Update(now, .2f, .7f, joy) == expected);
        // Rearming inside the cooldown may not create a delayed extra accent.
        assert(rapid.Update(now, .2f, now == 1020 ? 0.f : .7f, joy) == expected);
    }
    // Stress affects neck/tail lift while gaze follows the held keyframe.
    const auto base = held.Update(1300, .2f, 0.f, joy);
    one.Update(1300, .2f, 0.f, joy);
    auto accented = base;
    for(unsigned t=1320;t<1640;t+=20) {
        one.Update(t,.2f,0.f,joy);
        held.Update(t,.2f,0.f,joy);
    }
    for(unsigned t=1640;t<=1760;t+=20){
        accented=one.Update(t,.2f,t==1640?.7f:0.f,joy);
        const auto steady=held.Update(t,.2f,0.f,joy);
        if(t==1640) assert(accented[2]==steady[2]);
        // A late stress releases the held gaze into its next turn early.
        if(t==1760) assert(accented[2]>steady[2]+3.f);
    }
    const auto moved = one.Update(70000, 100.f, 20.f, SpeechIntent::kComfort);
    constexpr std::array<float, 5> limits{69, 43, 60, 83, 70};
    for (unsigned axis = 0; axis < moved.size(); ++axis) {
        assert(std::isfinite(moved[axis]) && std::abs(moved[axis]) <= limits[axis]);
        assert(std::abs(moved[axis] - accented[axis]) <= 5.05f);
    }
    one.Reset();
    assert(!one.active());
    const auto invalid = one.Update(70020, std::numeric_limits<float>::infinity(),
                                    std::numeric_limits<float>::quiet_NaN(), joy);
    assert(!one.active() && invalid == decltype(invalid){});

    SpeechMotion wrapped, normal;
    assert(wrapped.Update(UINT32_MAX - 9, .2f, .3f, joy) ==
           normal.Update(1000, .2f, .3f, joy));
    assert(wrapped.Update(10, .2f, .3f, joy) == normal.Update(1020, .2f, .3f, joy));
}
''')


if __name__ == '__main__':
    unittest.main()
