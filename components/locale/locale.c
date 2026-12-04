#include "locale.h"

#include <nvs_flash.h>
#include <string.h>

#define LOCALE_NVS_NAMESPACE "locale"
#define LOCALE_NVS_LANGUAGE "language"

typedef struct {
    const char* key;
    const char* value;
} LocaleStringPair;

static const LocaleStringPair locale_text_table[] = {
    {"Applications", "应用"},
    {"Settings", "设置"},
    {"System", "系统"},
    {"Language", "语言"},
    {"Hand Orient", "持握方向"},
    {"Units", "单位"},
    {"Time Format", "时间格式"},
    {"Date Format", "日期格式"},
    {"Log Level", "日志级别"},
    {"Log Device", "日志设备"},
    {"Log Baud Rate", "波特率"},
    {"Debug", "调试"},
    {"Heap Trace", "堆跟踪"},
    {"Sleep Method", "睡眠"},
    {"File Naming", "命名方式"},
    {"About", "关于"},
    {"Bluetooth", "蓝牙"},
    {"Power", "电源"},
    {"Display", "显示"},
    {"Storage", "存储"},
    {"Archive", "文件管理"},
    {"Saved", "已保存"},
    {"Sending...", "发送中..."},
    {"Paused", "已暂停"},
    {"Desktop", "桌面"},
    {"Animation Customize", "动画设置"},
    {"Spoofing Options", "欺骗选项"},
    {"[GPIO] RGB LED", "RGB灯"},
    {"Clock", "时钟"},
    {"Module Pins", "模块引脚"},
    {"Sound & Display", "音效显示"},
    {"Interface", "界面"},
    {"Backup Settings", "备份设置"},
    {"Input", "输入"},
    {"Protocols", "协议"},
    {"NFC", "NFC"},
    {"iButton", "iButton"},
    {"Passport", "护照"},
    {"Momentum", "Momentum"},
    {"OK", "确定"},
    {"Cancel", "取消"},
    {"Back", "返回"},
    {"Next", "下一步"},
    {"Yes", "是"},
    {"No", "否"},
    {"Retry", "重试"},
    {"Done", "完成"},
    {"Save", "保存"},
    {"Delete", "删除"},
    {"Error", "错误"},
    {"Error!", "错误!"},
    {"Unknown", "未知"},
    {"Working...", "处理中..."},
    {"Do not remove SD", "勿拔SD卡"},
    {"Setting Up PIN", "设置PIN"},
    {"PIN Setup", "PIN设置"},
    {"PIN mismatch!", "PIN不一致!"},
    {"Wrong PIN!", "PIN错误!"},
    {"PIN Activated!", "PIN已启用!"},
    {"PIN Code Settings", "PIN码设置"},
    {"Name is set!", "名称已设!"},
    {"Change Flipper Name", "更改设备名"},
    {"Happy Mode", "快乐模式"},
    {"Leave empty for default", "留空默认"},
    {"Removed", "已移除"},
    {"Unpair All Devices", "取消配对"},
    {"Broken", "已损坏"},
    {"Snooze", "稍后提醒"},
    {"Time", "时间"},
    {"Date", "日期"},
    {"Alarm", "闹钟"},
    {"Menu style", "菜单样式"},
    {"Battery Icon", "电池图标"},
    {"Show Clock", "显示时钟"},
    {"Reset to defaults", "恢复默认"},
    {"Custom", "自定义"},
    {"LCD Backlight", "背光"},
    {"UI Background", "背景色"},
    {"Colors", "颜色"},
    {"Direction", "方向"},
    {"Mix", "混合"},
    {"UI Foreground", "前景色"},
    {"Status LED", "状态灯"},
    {"LED Color", "灯颜色"},
    {"LED Brightness", "灯亮度"},
    {"LED Timeout", "灯超时"},
    {"LED Effect", "灯效果"},
    {"LED Speed", "灯速度"},
    {"Backlight Time", "背光时间"},
    {"Night Shift", "夜间模式"},
    {"Volume", "音量"},
    {"Stealth", "隐身"},
    {"Custom Color", "自定义色"},
    {"Reboot Type", "重启方式"},
    {"Battery Info", "电池信息"},
    {"Reboot", "重启"},
    {"Power OFF", "关机"},
    {"Name (max 8 chars)", "名称(8字)"},
    {"Register Tag", "注册标签"},
    {"Show MAC", "显示MAC"},
    {"Credits", "鸣谢"},
    {"Choose file type", "选择类型"},
    {"Register Tag Manually", "手动注册"},
    {"Imported!", "已导入!"},
    {"Enter Bluetooth MAC:", "输入MAC:"},
    {"Enter Bluetooth Payload:", "输入载荷:"},
    {"Choose tag type", "选择标签"},
    {"Apple AirTag", "AirTag"},
    {"Samsung SmartTag", "SmartTag"},
    {"Tile SmartTag", "Tile"},
    {"FindMy Flipper", "查找设备"},
    {"Broadcast Active", "广播中"},
    {"Broadcast Inactive", "未广播"},
    {"Config", "配置"},
    {"Bluetooth Name", "蓝牙名称"},
    {"Keyboard", "键盘"},
    {"Hold to exit", "长按退出"},
    {"Keynote", "演讲"},
    {"Space", "空格"},
    {"Media", "媒体"},
    {"Mouse", "鼠标"},
    {"Selecting...", "选择中..."},
    {"Mouse Clicker", "鼠标连点"},
    {"Left", "左键"},
    {"Middle", "中键"},
    {"Right", "右键"},
    {"Unpin", "取消固定"},
    {"Pin", "固定"},
    {"Go back", "返回"},
    {"Keep pinned", "保持固定"},
    {"New directory:", "新建目录:"},
    {"Rename directory:", "重命名目录:"},
    {"Rename file:", "重命名文件:"},
    {"Manage", "管理"},
    {"Actions", "操作"},
    {"Sub-GHz", "亚GHz"},
    {"Mode", "模式"},
    {"Out Level", "输出电平"},
    {"Read", "读取"},
    {"GPIO Manual Control", "GPIO手动"},
    {"Custom Pin (any GPIO)", "自定义引脚"},
    {"USB Channel", "USB通道"},
    {"UART Pins", "UART引脚"},
    {"GPIO Output Mode Test", "GPIO测试"},
    {"USB Serial", "USB串口"},
    {"Dolphin XP", "海豚经验"},
    {"Device Name (empty = default)", "设备名(空默认)"},
    {"Marquee", "滚动"},
    {"Standard", "标准"},
    {"None", "无"},
    {"Add Menu Item", "添加菜单项"},
    {"Built-in App", "内置应用"},
    {"Reset menu items?", "重置菜单?"},
    {"SD card required", "需要SD卡"},
    {"Misc", "其他"},
    {"Graphics", "图形"},
    {"Mainmenu", "主菜单"},
    {"Lockscreen", "锁屏"},
    {"Statusbar", "状态栏"},
    {"File Browser", "文件浏览"},
    {"General", "通用"},
    {"Reset Menu", "重置菜单"},
    {"Add Item", "添加项"},
    {"Remove Item", "移除项"},
    {"Asset Pack", "资源包"},
    {"Frequencies", "频率"},
    {"Dolphin", "海豚"},
    {"Level", "等级"},
    {"Screen", "屏幕"},
    {"Device Name", "设备名"},
    {"Show Momentum Intro", "显示开场"},
    {"Frequency in kHz", "频率kHz"},
    {"Static Freqs", "固定频率"},
    {"Hopper Freqs", "跳频"},
    {"WARDRIVING", "无线测绘"},
    {"REC", "录制"},
    {"IDLE", "空闲"},
    {"OK stop BACK exit", "OK停止 BACK退出"},
    {"OK start BACK exit", "OK开始 BACK退出"},
    {"Favorite App", "常用应用"},
    {"Dummy Mode App", "伪装应用"},
    {"Read RAW", "读原始"},
    {"Playlist", "播放列表"},
    {"Jammer", "干扰器"},
    {"Bruteforce", "暴力破解"},
    {"Add Manually", "手动添加"},
    {"Frequency Analyzer", "频谱分析"},
    {"Radio Settings", "无线设置"},
    {"Universal Remotes", "万能遥控"},
    {"Learn New Remote", "学习遥控"},
    {"Saved Remotes", "已存遥控"},
    {"Extra Actions", "更多操作"},
    {"Emulate", "模拟"},
    {"Write ID", "写ID"},
    {"Spectrum Analyzer", "频谱仪"},
    {"MouseJacker", "鼠标劫持"},
    {"Spam", "广播"},
    {"Walk", "探索"},
    {"Select Wifi", "选网络"},
    {"Capture Handshake", "抓握手包"},
    {"Deauth", "断连攻击"},
    {"Sniff", "嗅探"},
    {"Open Map File", "打开地图"},
    {"Hopper scan...", "跳频扫描"},
    {"Decoding...", "解码中"},
    {"Locked", "已锁定"},
    {"Unlocked", "已解锁"},
    {"Reading 1/2", "读取1/2"},
    {"Don't move card", "勿移动卡"},
    {"Connect me to computer", "连接电脑"},
    {"Press OK to register", "按OK注册"},
    {"Connect", "连接"},
    {"Networks", "网络列表"},
    {"No networks found", "未发现网络"},
    {"Hold OK", "长按OK"},
    {"OK pause/resume", "OK暂停恢复"},
    {"NRF24 not found", "未检测到模块"},
    {"Rename", "重命名"},
    {"NewDir", "新建"},
    {"Copy", "复制"},
    {"Cut", "剪切"},
    {"Paste", "粘贴"},
    {"Move", "移动"},
    {"Run", "运行"},
    {"Info", "信息"},
    {"Show", "显示"},
    {"Empty", "空"},
    {"Favorites", "收藏夹"},
    {"Apps", "应用"},
    {"Browser", "浏览"},
    {"Internal", "内部"},
    {"<Empty>", "空目录"},
    {"Cannot start app", "无法启动"},
    {"Ok", "确定"},
    {"back to keyboard", "返回键盘"},
    {"MP3 Player", "音乐播放"},
    {"Playing", "播放中"},
    {"Stopped", "已停止"},
    {"Play", "播放"},
    {"Pause", "暂停"},
    {"No tracks", "无曲目"},
    {"Start", "开始"},
    {"Stop", "停止"},
    {"Game Over", "游戏结束"},
    {"UPDATING", "更新中"},
    {"Update Failed!", "更新失败"},
    {"to retry, hold to abort", "长按重试"},
    {"Exit", "退出"},
    {"Install", "安装"},
    {"Invalid manifest", "清单无效"},
    {"Numpad", "数字键盘"},
    {"Mouse Jiggler", "鼠标抖动"},
    {"PushToTalk", "对讲"},
    {"Bluetooth Remote Name", "蓝牙名称"},
    {"Baudrate", "波特率"},
    {"RTS/DTR Pins", "流控引脚"},
    {"Out P-P", "推挽输出"},
    {"In Pull-Up", "上拉输入"},
    {"In Pull-Dn", "下拉输入"},
    {"In Float", "浮空输入"},
    {"Low", "低"},
    {"High", "高"},
    {"DE/RE Pin", "使能引脚"},
    {"Keynote Vertical", "竖屏演讲"},
    {"Mouse Jiggler Stealth", "隐身抖动"},
    {"Menu Style", "菜单样式"},
    {"Lock On Boot", "开机锁定"},
    {"Left Handed", "左手模式"},
    {"Extract MFC Keys", "提取密钥"},
    {"Clone", "克隆"},
    {"NFC not attached", "未连接NFC"},
    {"NFC Tools", "NFC工具"},
    {"NFC Magic", "NFC魔术"},
    {"RFID Detector", "RFID探测"},
    {"Mifare Fuzzer", "门禁测试"},
    {"RFID2 Reader", "读卡器"},
    {"Sub-GHz radio not found", "射频未连接"},
    {"no log yet", "无记录"},
    {"WS1850S not found", "未找到芯片"},
    {"present a card...", "请放卡..."},
    {"Back=exit", "返回退出"},
    {"Card lost", "卡片丢失"},
    {"Exit to NFC Menu?", "退出NFC?"},
    {"All unsaved data will be lost", "未存数据丢失"},
    {"Change UID", "改UID"},
    {"Emulate UID", "模拟UID"},
    {"Write", "写入"},
    {"Wipe (Chameleon)", "擦除卡"},
    {"Restore to Original State", "恢复原状"},
    {"Disconnect", "断开"},
    {"Parsing", "解析中"},
    {"Retry Reading?", "重试读取?"},
    {"Save the Key?", "保存密钥?"},
    {"Skip", "跳过"},
    {"Lost the tag!", "标签丢失!"},
    {"Touch the reader", "触碰读卡器"},
    {"Emulating...", "模拟中..."},
    {"Check Magic Tag", "检查魔术卡"},
    {"List", "列表"},
    {"Vertical", "竖屏"},
    {"Compact", "紧凑"},
    {"Current", "当前"},
    {"Brief", "简洁"},
    {"Full", "完整"},
    {"Bar", "条状"},
    {"Default", "默认"},
    {"Item", "项目"},
    {"Down", "下移"},
    {"App or Script", "应用或脚本"},
    {"Move Item", "移动项"},
    {"Anim Speed", "动画速度"},
    {"Cycle Anims", "循环动画"},
    {"Unlock Anims", "解锁动画"},
    {"Locked USB RPC", "锁USB RPC"},
    {"Locked BLE RPC", "锁BLE RPC"},
    {"Allow Poweroff", "允许关机"},
    {"Show Time", "显示时间"},
    {"Show Seconds", "显示秒"},
    {"Show Date", "显示日期"},
    {"Show Statusbar", "显示状态栏"},
    {"Unlock Prompt", "解锁提示"},
    {"Skip Sliding Animation", "跳过滑动"},
    {"Status Icons", "状态图标"},
    {"Bar Borders", "状态栏边框"},
    {"Bar Background", "状态栏背景"},
    {"Folders Above Files", "目录优先"},
    {"Show Hidden Files", "显示隐藏"},
    {"Show Internal Tab", "显示内部"},
    {"Show Path", "显示路径"},
    {"Text Scroll", "文本滚动"},
    {"Midnight Format", "午夜格式"},
    {"Default Freqs", "默认频率"},
    {"Mood", "心情"},
    {"Dolphin Sad Timer", "海豚计时"},
    {"Dark Mode", "深色模式"},
    {"Add frequency...", "添加频率..."},
    {"Name", "名称"},
    {"Frequency", "频率"},
    {"OFF", "关"},
    {"Resume", "继续"},
    {"End", "结束"},
    {"Press to continue", "按键继续"},
    {"Will run", "将运行"},
    {"File", "文件"},
    {"ERROR", "错误"},
    {"ERROR:", "错误:"},
    {"Too many keys are held", "按键过多"},
    {"No keys are held", "无按键"},
    {"Bad USB", "Bad USB"},
};

static const LocaleStringPair locale_app_table[] = {
    {"subghz", "亚GHz"},
    {"findmy", "查找设备"},
    {"flipper_pong", "乒乓"},
    {"fz_nrf24_jammer", "2.4G干扰"},
    {"nfc_magic", "NFC魔术"},
    {"nfc_rfid_detector", "RFID探测"},
    {"qrcode", "二维码"},
    {"rfid2_reader", "RFID2读卡"},
    {"tamagotchi_p1", "电子宠物"},
    {"weather_station", "气象站"},
    {"xyz_vh8t_slots", "老虎机"},
    {"flipper_xremote", "万能遥控"},
    {"about", "关于"},
    {"key_copier", "钥匙复制"},
    {"bt_settings", "蓝牙"},
    {"tetris", "俄罗斯方块"},
    {"totp", "验证器"},
    {"zerofido", "安全密钥"},
    {"nfc_tools", "NFC工具"},
    {"blackjack", "21点"},
    {"blackjack_split", "分牌21点"},
    {"game15", "数字华容"},
    {"mifare_fuzzer", "门禁测试"},
    {"nfc", "NFC"},
    {"snake20", "贪吃蛇"},
    {"texas_holdem", "德州扑克"},
    {"infrared", "红外"},
    {"animation_customize", "动画设置"},
    {"asteroids", "小行星"},
    {"spoofing_settings", "欺骗选项"},
    {"subghz_toolkit", "遥控工具"},
    {"recorder", "录音机"},
    {"rgb_led", "RGB灯"},
    {"nrf24", "2.4G模块"},
    {"ble_spam", "蓝牙广播"},
    {"wlan", "WiFi"},
    {"ble_detector", "蓝牙探测"},
    {"hotspot_arcade", "热点街机"},
    {"macro_pad", "宏键盘"},
    {"wardriving", "无线测绘"},
    {"bad_usb", "Bad USB"},
    {"language", "语言"},
    {"proto_pirate", "海盗协议"},
    {"doom_fap", "DOOM"},
    {"passport", "护照"},
    {"clock", "时钟"},
    {"dice_app", "骰子"},
    {"momentum_app", "Momentum"},
    {"archive", "文件管理"},
    {"storage", "存储"},
    {"gpio", "GPIO"},
    {"ibutton", "iButton"},
    {"lfrfid", "RFID"},
    {"u2f", "U2F"},
    {"nfc_rfid_detector", "RFID探测"},
    {"t5577", "T5577"},
    {"subghz_test", "Sub-GHz测试"},
    {"usb_mouse", "USB鼠标"},
    {"hid_usb", "USB键鼠"},
    {"hid_ble", "蓝牙键鼠"},
    {"subghz_remote", "遥控器"},
    {"esp_now", "邻网嗅探"},
};

static bool locale_language_loaded = false;
static LocaleLanguage locale_language_cached = LocaleLanguageEnglish;

bool locale_language_is_set(void) {
    nvs_handle_t nvs;
    uint8_t value;
    if(nvs_open(LOCALE_NVS_NAMESPACE, NVS_READONLY, &nvs) != ESP_OK) return false;
    bool found = nvs_get_u8(nvs, LOCALE_NVS_LANGUAGE, &value) == ESP_OK;
    nvs_close(nvs);
    return found;
}

LocaleLanguage locale_language_get(void) {
    if(locale_language_loaded) return locale_language_cached;

    nvs_handle_t nvs;
    uint8_t value = 0;
    locale_language_cached = LocaleLanguageEnglish;
    if(nvs_open(LOCALE_NVS_NAMESPACE, NVS_READONLY, &nvs) == ESP_OK) {
        if(nvs_get_u8(nvs, LOCALE_NVS_LANGUAGE, &value) == ESP_OK) {
            if(value == (uint8_t)LocaleLanguageChinese) {
                locale_language_cached = LocaleLanguageChinese;
            }
        }
        nvs_close(nvs);
    }
    locale_language_loaded = true;
    return locale_language_cached;
}

void locale_language_set(LocaleLanguage language) {
    locale_language_cached = language;
    locale_language_loaded = true;
    nvs_handle_t nvs;
    if(nvs_open(LOCALE_NVS_NAMESPACE, NVS_READWRITE, &nvs) != ESP_OK) return;
    if(nvs_set_u8(nvs, LOCALE_NVS_LANGUAGE, (uint8_t)language) == ESP_OK) nvs_commit(nvs);
    nvs_close(nvs);
}

bool locale_str_is_cjk(const char* text) {
    if(!text) return false;
    for(const unsigned char* p = (const unsigned char*)text; *p; p++) {
        if(*p >= 0x80) return true;
    }
    return false;
}

const char* locale_translate(const char* text) {
    if(!text) return text;
    if(locale_language_get() != LocaleLanguageChinese) return text;
    unsigned char c = (unsigned char)text[0];
    if(!((c >= 'A' && c <= 'Z') || (c >= 'a' && c <= 'z') || c == '[')) return text;
    for(size_t i = 0; i < COUNT_OF(locale_text_table); i++) {
        if(!strcmp(text, locale_text_table[i].key)) return locale_text_table[i].value;
    }
    return text;
}

const char* locale_app_name(const char* appid, const char* fallback) {
    if(locale_language_get() != LocaleLanguageChinese) return fallback;
    if(!appid) return locale_translate(fallback);
    for(size_t i = 0; i < COUNT_OF(locale_app_table); i++) {
        if(!strcmp(appid, locale_app_table[i].key)) return locale_app_table[i].value;
    }
    return fallback;
}

LocaleMeasurementUnits locale_get_measurement_unit(void) {
    return (LocaleMeasurementUnits)furi_hal_rtc_get_locale_units();
}

void locale_set_measurement_unit(LocaleMeasurementUnits format) {
    furi_hal_rtc_set_locale_units((FuriHalRtcLocaleUnits)format);
}

LocaleTimeFormat locale_get_time_format(void) {
    return (LocaleTimeFormat)furi_hal_rtc_get_locale_timeformat();
}

void locale_set_time_format(LocaleTimeFormat format) {
    furi_hal_rtc_set_locale_timeformat((FuriHalRtcLocaleTimeFormat)format);
}

LocaleDateFormat locale_get_date_format(void) {
    return (LocaleDateFormat)furi_hal_rtc_get_locale_dateformat();
}

void locale_set_date_format(LocaleDateFormat format) {
    furi_hal_rtc_set_locale_dateformat((FuriHalRtcLocaleDateFormat)format);
}

float locale_fahrenheit_to_celsius(float temp_f) {
    return (temp_f - 32.0f) / 1.8f;
}

float locale_celsius_to_fahrenheit(float temp_c) {
    return temp_c * 1.8f + 32.0f;
}

void locale_format_time(
    FuriString* out_str,
    const DateTime* datetime,
    const LocaleTimeFormat format,
    const bool show_seconds) {
    furi_check(out_str);
    furi_check(datetime);

    uint8_t hours = datetime->hour;
    uint8_t am_pm = 0;
    if(format == LocaleTimeFormat12h) {
        if(hours > 12) {
            hours -= 12;
            am_pm = 2;
        } else {
            am_pm = 1;
        }
        if(hours == 0) {
            hours = 12;
        }
    }

    if(show_seconds) {
        furi_string_printf(out_str, "%02u:%02u:%02u", hours, datetime->minute, datetime->second);
    } else {
        furi_string_printf(out_str, "%02u:%02u", hours, datetime->minute);
    }

    if(am_pm > 0) {
        furi_string_cat_printf(out_str, " %s", (am_pm == 1) ? "AM" : "PM");
    }
}

void locale_format_date(
    FuriString* out_str,
    const DateTime* datetime,
    const LocaleDateFormat format,
    const char* separator) {
    furi_check(out_str);
    furi_check(datetime);
    furi_check(separator);

    if(format == LocaleDateFormatDMY) {
        furi_string_printf(
            out_str,
            "%02u%s%02u%s%04u",
            datetime->day,
            separator,
            datetime->month,
            separator,
            datetime->year);
    } else if(format == LocaleDateFormatMDY) {
        furi_string_printf(
            out_str,
            "%02u%s%02u%s%04u",
            datetime->month,
            separator,
            datetime->day,
            separator,
            datetime->year);
    } else {
        furi_string_printf(
            out_str,
            "%04u%s%02u%s%02u",
            datetime->year,
            separator,
            datetime->month,
            separator,
            datetime->day);
    }
}

void locale_on_system_start(void) {
}
