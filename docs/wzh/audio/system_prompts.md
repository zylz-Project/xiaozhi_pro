# WZH 固定播报与首次引导音包

三款固件内嵌离线语音资源。开机问候、对话提示、警示和动物声音也使用本地音频。运行时由同一个 AudioService 播放。

| 音包 | 内容 | 构建选型及文案 |
| --- | --- | --- |
| 固定系统播报 | 配网、设备激活、验证码数字、问候、就绪、升级、低电量和关机，共 17 条 | 大熊猫、小熊猫共用「樱桃丸子 2.0」，恐龙使用「阳光青年 2.0」。 [文案与制作参数](../../../main/assets/wzh_system_prompts.json) · [录音试听](system_prompts_preview.html) |
| 离线互动提示 | 玩法、未联网、正在连接语音服务、六条触摸回应、过热、暂停动作及两条开机问候，共 13 条 | 沿用固定系统播报的产品音色。 [文案与模型版本](../../../main/assets/wzh_interaction_prompts.json) · [录音试听](system_prompts_preview.html#offline-interaction) |
| 首次引导及陪伴提示 | 13 段首次教程、无人陪伴和高级提示，共 16 条 | 小安用 `an`，星宝用 `xing`，小龙用 `long`。 [引导录音与哈希](../../../main/assets/wzh_onboarding_voices/manifest.json) · [设备使用的文案](../../../main/boards/common/wzh/wzh_onboarding_transcript.h) |

音包由 `CONFIG_WZH_SYSTEM_PROMPTS` 启用。CMake 按板型选择 Ogg/Opus，同名文件沿用原有 `Lang::Sounds::OGG_*` 符号。来源清单记录音色 ID、原始录音和固件音频的哈希。 [构建选型](../../../main/CMakeLists.txt) · [播报校验](../../../scripts/cmake/wzh_system_prompts.cmake)

关机使用上一版的「我要休息啦，下次再一起玩吧！」原录音，文案清单保留对应文件哈希。CMake 校验后按内容更新构建目录里的播报副本，恢复旧录音时也会更新嵌入文件。 [关机试听](system_prompts_preview.html)

## 播放时序

- 首次教程先演示触摸、拿起、动作口令和唤醒。Wi-Fi 流程需要时等待手机进入热点页面。恐龙选择 4G 时略过 Wi-Fi 相关提示。网络可用后，首次双击继续联网介绍，再进入对话。设备按有效进度恢复，引导任务或进度记录出错时允许继续常规使用。 [引导实现](../../../main/boards/common/wzh/wzh_onboarding.cc)
- 配网提示等待开机音画及已预留的本地播放。设备激活播报先停止冲突音效，在同一播放代次播放引导和验证码数字。 [系统播报任务](../../../main/boards/common/wzh/wzh_system_prompts.cc) · [应用流程](../../../main/application.cc)
- 开机从三条角色问候中随机选一条。未联网时双击会听到「我还没有连接网络。帮我连上网，就能聊天啦。」若播放前网络已恢复，设备撤销这条提示。联网后双击可重试语音服务激活。 [系统播报任务](../../../main/boards/common/wzh/wzh_system_prompts.cc)
- 稳定低电时在空闲且未录音或维护时播放提醒，持续低电每 10 分钟最多一次。提示被打断且未自然播完，可在下次空闲重试。
- 长按关机先停止互动，保护允许时有限归中并释放舵机。告别语音的入队与排空共享 8 秒上限，电源任务继续监控欠压。临界欠压直接切断电源。 [电源保护](../hardware/sensing_and_protection.md)

## 校验与替换

构建主机需要 Python、ffmpeg 和 ffprobe。固定播报校验格式、时长、文案、来源和哈希。首次引导校验文件集合、Ogg 标识、文案与哈希。

```sh
python3 scripts/audio/prepare_wzh_system_prompts.py --validate \
  --profile dinosaur --output main/assets/wzh_system_voices/dinosaur
python3 scripts/audio/prepare_wzh_system_prompts.py --validate \
  --profile panda --output main/assets/wzh_system_voices/panda

for profile in dinosaur panda; do
  python3 scripts/audio/prepare_wzh_system_prompts.py --validate --profile "$profile" \
    --manifest main/assets/wzh_interaction_prompts.json \
    --output "main/assets/wzh_interaction_voices/$profile"
done

python3 scripts/audio/validate_wzh_onboarding.py an
python3 scripts/audio/validate_wzh_onboarding.py xing
python3 scripts/audio/validate_wzh_onboarding.py long
```

固定播报和互动提示使用火山引擎豆包语音 WebSocket 双向流式 V3 的 `seed-tts-2.0`。音色 ID 写在各文案清单的 `volcengine_voice_id` 中。制作主机需要 Python `websockets`。终端会提示输入豆包语音控制台发放的 Key。生成器接收 24 kHz PCM，在产品目标语速下按 −19.5 dBFS 门限 RMS 调整，保留 −1.5 dBFS 峰值余量，再编码为 Ogg/Opus。 [固定播报制作脚本](../../../scripts/audio/prepare_wzh_system_prompts.py) · [火山引擎接口](https://docs.volcengine.com/docs/doubao-voice/websocket-bidirectional-streaming-v3?lang=zh)

```sh
python3 scripts/audio/prepare_wzh_system_prompts.py --profile panda --provider volcengine \
  --output /tmp/new-panda-system-pack
```

更新互动提示时传入对应的文案清单。为恐龙生成时使用 `--profile dinosaur`。校验和试听通过后替换对应音包。

```sh
python3 scripts/audio/prepare_wzh_system_prompts.py --profile panda --provider volcengine \
  --manifest main/assets/wzh_interaction_prompts.json --output /tmp/new-panda-interaction-pack
```

更新首次引导时，按产品目录和现有键生成 Ogg，更新清单和固件使用的对应文案。先校验三套音包，再分别构建。实机检查语速、数字清晰度、首字和尾字，覆盖首开机、老设备升级、Wi-Fi 和 4G、进入/退出教程、低电与关机。 [首次引导制作脚本](../../../scripts/audio/prepare_wzh_onboarding.py) · [整机验收](../product/product_acceptance.md)
