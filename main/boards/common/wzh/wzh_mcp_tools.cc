#include "wzh_mcp_tools.h"

#include <cstdio>
#include <string>

#include <esp_log.h>

#include "mcp_server.h"

#include "wzh_audio_hub.h"
#include "wzh_audio_player.h"
#include "wzh_audio_store.h"
#include "wzh_product.h"

#define TAG "WzhMcpTools"

namespace wzh {
namespace {

std::string FormatBytes(uint64_t bytes) {
    char buf[32];
    if (bytes >= 1024 * 1024) {
        snprintf(buf, sizeof(buf), "%.1fMB", static_cast<double>(bytes) / 1024 / 1024);
    } else {
        snprintf(buf, sizeof(buf), "%lluKB", static_cast<unsigned long long>(bytes / 1024));
    }
    return buf;
}

}  // namespace

void RegisterAudioMcpTools(const char* prefix, AudioStore* store, AudioPlayer* player) {
    auto& mcp = McpServer::GetInstance();
    const std::string ns = std::string("self.") + prefix;

    mcp.AddTool(ns + ".sound_list",
                "列出用户调校的优先音画配套，以及外置 Flash 的离线声音。"
                "用户询问“你都会哪些叫声/有哪些本地声音”时使用。",
                PropertyList(), [store, player](const PropertyList&) -> ReturnValue {
                    const auto files = store->Snapshot();
                    const auto pairs = player->PairedFiles();
                    if (files.empty() && pairs.empty()) {
                        return std::string("本地没有保存任何声音");
                    }
                    std::string result =
                        "共 " + std::to_string(files.size() + pairs.size()) + " 个声音：\n";
                    result += "优先调校配套 " + std::to_string(pairs.size()) + " 套：\n";
                    for (size_t i = 0; i < pairs.size(); ++i)
                        result += std::to_string(kUserPairIndexBase + i) + ": " + pairs[i].name +
                                  " [调校配套]\n";
                    char line[160];
                    for (size_t i = 0; i < files.size(); ++i) {
                        snprintf(line, sizeof(line), "%u: %s [%s, %lu秒]\n",
                                 static_cast<unsigned>(i), files[i].name, files[i].category,
                                 static_cast<unsigned long>(files[i].duration_ms / 1000));
                        result += line;
                    }
                    return result;
                });

    mcp.AddTool(ns + ".sound_play",
                "试听一个本地声音。优先按名称精确匹配；也可以传目录下标。"
                "正在播放其他音频时会拒绝。",
                PropertyList({
                    Property("name", kPropertyTypeString, std::string("")),
                    Property("index", kPropertyTypeInteger, -1, -1, 1000),
                }),
                [store, player](const PropertyList& properties) -> ReturnValue {
                    const auto name = properties["name"].value<std::string>();
                    const auto index = properties["index"].value<int>();
                    int target = -1;
                    if (index >= 0) {
                        target = index;
                    } else if (!name.empty()) {
                        target = player->FindSoundIndex(name.c_str());
                        if (target < 0) {
                            return std::string("找不到声音：") + name;
                        }
                    } else {
                        return std::string("需要提供 name 或 index");
                    }
                    if (!player->PlayIndex(target)) {
                        return std::string("当前无法播放（正在播放其他音频或写入中）");
                    }
                    return true;
                });

    mcp.AddUserOnlyTool(ns + ".sound_delete",
                        "删除一个本地声音文件。用户明确要求删除某个叫声时使用；"
                        "删除后数据空间暂不回收，下次音频同步时会自动整理。",
                        PropertyList({Property("name", kPropertyTypeString)}),
                        [store](const PropertyList& properties) -> ReturnValue {
                            std::string error;
                            const auto name = properties["name"].value<std::string>();
                            if (!store->DeleteFile(name, &error)) {
                                return std::string("删除失败：") + error;
                            }
                            return true;
                        });

    mcp.AddUserOnlyTool(
        ns + ".flash_erase",
        "擦除本地音频 Flash 上的全部声音（不可恢复）。必须由用户明确提出，"
        "并且 confirm 参数必须为 ERASE 才会执行。",
        PropertyList({Property("confirm", kPropertyTypeString)}),
        [store](const PropertyList& properties) -> ReturnValue {
            if (properties["confirm"].value<std::string>() != "ERASE") {
                return std::string("需要 confirm=ERASE 才能擦除");
            }
            if (store->IsWriting()) {
                return std::string("另一个写入正在进行，稍后再试");
            }
            if (!store->EraseAllAsync(
                    [](bool ok) { ESP_LOGI(TAG, "全片擦除%s", ok ? "完成" : "失败"); })) {
                return std::string("无法启动擦除任务");
            }
            return std::string("擦除已在后台开始，预计几十秒，可用 flash_status 查询");
        });

    mcp.AddTool(ns + ".flash_status",
                "返回本地音频 Flash 状态：芯片型号、目录格式、文件数、已用/剩余空间。",
                PropertyList(), [store](const PropertyList&) -> ReturnValue {
                    const auto directory = store->GetDirectoryStatus();
                    if (directory.file_count < 0) {
                        return std::string("外部音频 Flash：") + wzh_flash_type_name() +
                               (store->capacity() ? "，音频目录读取异常" : "，芯片未就绪");
                    }
                    char buf[192];
                    snprintf(buf, sizeof(buf),
                             "芯片: %s\n目录: %s\n文件数: %d\n已用: %s\n剩余: %s\n状态: %s",
                             wzh_flash_type_name(),
                             directory.layout == AudioStore::Layout::kV3       ? "v3 (CRC 保护)"
                             : directory.layout == AudioStore::Layout::kLegacy ? "v1/v2 (老工程)"
                                                                               : "空",
                             directory.file_count, FormatBytes(store->used_bytes()).c_str(),
                             FormatBytes(store->free_bytes()).c_str(),
                             store->IsWriting() ? "写入中" : "空闲");
                    return std::string(buf);
                });

    ESP_LOGI(TAG, "Registered audio MCP tools under %s.*", ns.c_str());
}

void RegisterHubMcpTools(const char* prefix, AudioHub* hub) {
    auto& mcp = McpServer::GetInstance();
    const std::string name = std::string("self.") + prefix;
    mcp.AddTool(name + ".sync_status", "查看 Audio Hub 绑定状态、激活码和本地目录版本。",
                PropertyList(), [hub](const PropertyList&) -> ReturnValue {
                    hub->EnsureInitialized();
                    const auto revision = hub->revision();
                    const auto activation = hub->activated() ? "已绑定" : hub->activation_code();
                    return "设备ID: " + hub->device_id() +
                           "\n状态: " + AudioHub::StatusName(hub->status()) +
                           "\n激活: " + activation + "\n目录版本: " + revision;
                });
    mcp.AddUserOnlyTool(name + ".sync_now", "检查 Audio Hub 音频清单。", PropertyList(),
                        [hub](const PropertyList&) -> ReturnValue {
                            if (!hub->RequestCheck())
                                return std::string("当前无法检查清单，请稍后查看 Audio Hub 状态");
                            return std::string("已请求检查清单，请在管理页选择更新的文件");
                        });
}

}  // namespace wzh
