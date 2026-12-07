#ifndef WZH_ONBOARDING_TRANSCRIPT_H_
#define WZH_ONBOARDING_TRANSCRIPT_H_

#include <cstddef>

namespace wzh {
// Keep these product-specific transcripts synchronized with the audio manifest.
inline const char* OnboardingTranscript(std::size_t step) {
#if CONFIG_BOARD_TYPE_WZH_CRAWLPANDA
#define WZH_TRANSCRIPT(crawl, tail, dinosaur) crawl
#elif CONFIG_BOARD_TYPE_WZH_TAILREDPANDA
#define WZH_TRANSCRIPT(crawl, tail, dinosaur) tail
#elif CONFIG_BOARD_TYPE_WZH_DINOSAUR
#define WZH_TRANSCRIPT(crawl, tail, dinosaur) dinosaur
#else
#define WZH_TRANSCRIPT(crawl, tail, dinosaur) ""
#endif
    static constexpr const char* kTranscripts[] = {
        WZH_TRANSCRIPT(  // intro
            "你好呀，我是小华，你的大熊猫伙伴！", "你好呀，我是小武，你的小熊猫伙伴！",
            "你好呀，我是小威，你的小恐龙伙伴！"),
        WZH_TRANSCRIPT(  // touch
            "摸摸我的脑袋吧，轻轻一下就好。", "轻轻摸摸我的小脑袋吧。",
            "别看我牙齿大，我可喜欢被摸头了。你试试？"),
        WZH_TRANSCRIPT(  // motion
            "也可以抱起来轻轻晃一晃，我会挥挥爪子给你看。", "抱起来晃一晃，我会摇摇尾巴给你看。",
            "抱起来轻轻晃一晃，我的脑袋就转过来找你。"),
        WZH_TRANSCRIPT(  // cmd1
            "不用连网，我也听得懂话。说一声“摇摇头”，我就摇给你看。",
            "不连网也听得懂。喊一声“摇摇头”，我就摇给你看。",
            "不联网也听得懂。说一声“摇摇头”，我就摇给你看。"),
        WZH_TRANSCRIPT(  // net_invite
            "想跟我聊天、听我讲故事，就用手机帮我连上网。现在不连也行，我还能陪你玩。",
            "想跟我聊天、听我讲故事，或者换个声音，就用手机帮我连上网。现在不连也行，我还能陪你玩"
            "。",
            "想跟我聊天、听我讲故事，就用手机帮我连上网。现在不连也行，我还能陪你玩。"),
        WZH_TRANSCRIPT(  // wake
            "想聊天时，叫我“小华小华”，也可以连按两下电源键。",
            "想聊天时，叫我“小武小武”，也可以连按两下电源键。",
            "想聊天时，叫我“小威小威”，也可以连按两下电源键。"),
        WZH_TRANSCRIPT(  // BLE connection
            "接下来用手机帮我连网吧。请先打开手机蓝牙，再打开泽元灵智小程序，在附近设备里找到我，点"
            "击连接。",
            "接下来用手机帮我连网吧。请先打开手机蓝牙，再打开泽元灵智小程序，在附近设备里找到我，点"
            "击连接。",
            "接下来用手机帮我连网吧。请先打开手机蓝牙，再打开泽元灵智小程序，在附近设备里找到我，点"
            "击连接。"),
        WZH_TRANSCRIPT(  // Wi-Fi configuration
            "连接成功后，进入设备页面，点击更改网络，选择家里的二点四 G 网络，输入密码并连接。",
            "连接成功后，进入设备页面，点击更改网络，选择家里的二点四 G 网络，输入密码并连接。",
            "连接成功后，进入设备页面，点击更改网络，选择家里的二点四 G 网络，输入密码并连接。"),
        WZH_TRANSCRIPT(  // connected
            "我连上网啦！来，跟我说说话吧。", "我连上网啦！来，跟我说说话吧。",
            "我连上网啦！来，跟我说说话吧。"),
        WZH_TRANSCRIPT(  // ability
            "我能陪你聊天、讲故事、放音乐，还能查天气。也能学个新声音，用那个声音陪你说话。",
            "我可以跟你聊天、讲故事、放音乐，也能查天气。还能学个新声音说话。",
            "我能陪你聊天、讲故事、放音乐，还能查天气。也能学个新声音。"),
        WZH_TRANSCRIPT(  // interrupt
            "我说话的时候，先说一声“等一下”，或者“我要说话”，我就停下来听你。",
            "我说话的时候，先说一声“等一下”，或者“我要说话”，我就停下来听你。",
            "我说话的时候，先说一声“等一下”，或者“我要说话”，我就停下来听你。"),
        WZH_TRANSCRIPT(  // clone
            "想让我换个声音，就说“我想复刻音色”。", "想让我换个声音，就说“我想复刻音色”。",
            "想让我换个声音，就说“我想复刻音色”。"),
        WZH_TRANSCRIPT(  // farewell
            "想结束聊天，就连按两下电源键。下次再来找我玩吧！",
            "想结束聊天，就连按两下电源键。下次再来找我玩吧！",
            "想结束聊天，就连按两下电源键。下次再来找我玩吧！"),
        WZH_TRANSCRIPT(  // idle_miss
            "你去忙什么啦？我在这儿想你。", "好久没听见你啦，我有点想你。",
            "你不在，我就自己玩。有点想你了。"),
    };
#undef WZH_TRANSCRIPT
    return step < sizeof(kTranscripts) / sizeof(kTranscripts[0]) ? kTranscripts[step] : "";
}

}  // namespace wzh
#endif  // WZH_ONBOARDING_TRANSCRIPT_H_
