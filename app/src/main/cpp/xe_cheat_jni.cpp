// SPDX-License-Identifier: WTFPL
// 金手指引擎(xenia/cheat_engine)的 JNI 桥:游戏里的 CheatDialog 通过它做内存
// 搜索、写入、锁定。
//  - 数值一律按"原始位"用 long 传递(浮点也是位模式),显示文本由
//    cheat_format_value 统一生成,和 Windows 版保持一致。
//  - 类型/比较方式的编号与 cheat_engine.h 的枚举一致(Java 侧有同名常量)。
//  - 列表类的返回值用 String[],每项以 \t 分隔字段,省得为几种结构各建一个类。
#include <jni.h>

#include <cstdint>
#include <optional>
#include <string>
#include <vector>

#include "ax360e_emu.h"
#include "third_party/fmt/include/fmt/format.h"
#include "xenia/cheat_engine.h"
#include "xenia/emulator.h"

namespace ae {
extern EmulatorApp* g_windowed_app_ref;
}

namespace {

using xe::cheat::CheatEngine;
using xe::cheat::CheatEntry;
using xe::cheat::ResultItem;
using xe::cheat::ScanRequest;
using xe::cheat::ValueType;

CheatEngine* engine() {
    return (ae::g_windowed_app_ref && ae::g_windowed_app_ref->emu)
               ? ae::g_windowed_app_ref->emu->cheat_engine()
               : nullptr;
}

std::string to_std(JNIEnv* env, jstring text) {
    if (!text) return {};
    const char* chars = env->GetStringUTFChars(text, nullptr);
    std::string out(chars ? chars : "");
    env->ReleaseStringUTFChars(text, chars);
    return out;
}

jstring to_jstring(JNIEnv* env, const std::string& text) {
    return env->NewStringUTF(text.c_str());
}

// 名字要能放进 "\t" 分隔的列表和 TOML:控制字符换成空格。
std::string sanitize_name(std::string name) {
    std::string out;
    out.reserve(name.size());
    for (size_t i = 0; i < name.size();) {
        const unsigned char c = static_cast<unsigned char>(name[i]);
        // JNI 给的是 CESU-8:增补平面字符是代理对(高、低两半各一个三字节序列,
        // 首字节都是 0xED、次字节 A0 以后),toml 写盘要标准 UTF-8,这里两半都丢掉。
        const unsigned char next =
            i + 1 < name.size() ? static_cast<unsigned char>(name[i + 1]) : 0;
        if (c == 0xED && (next & 0xF0) >= 0xA0) {
            i += 3;
            continue;
        }
        out.push_back((c < 0x20 || c == 0x7F) ? ' ' : char(c));
        ++i;
    }
    return out;
}

std::string format_value(ValueType type, uint64_t value, bool hex) {
    return xe::cheat::FormatValue(type, value, hex);
}

// ---- java.lang.Long 的装箱(Long 的构造函数在注册时缓存) ----
jclass g_class_long = nullptr;
jmethodID g_long_ctor = nullptr;

jobject box_long(JNIEnv* env, uint64_t value) {
    return env->NewObject(g_class_long, g_long_ctor, jlong(value));
}

std::string now_text(const CheatEntry& entry, bool hex) {
    return entry.current_readable
               ? format_value(entry.type, entry.current, hex)
               : std::string("-");
}

// public native int cheat_first_search(int type,int op,boolean aligned,long value,long value2,long range_begin,long range_end)
jint j_cheat_first_search(JNIEnv* env, jobject, jint type, jint op,
                          jboolean aligned, jlong value, jlong value2,
                          jlong range_begin, jlong range_end) {
    CheatEngine* cheat_engine = engine();
    if (!cheat_engine) return int(xe::cheat::ScanStatus::kNoTitle);
    ScanRequest request;
    request.type = ValueType(type);
    request.op = xe::cheat::CompareOp(op);
    request.aligned = aligned == JNI_TRUE;
    request.value = uint64_t(value);
    request.value2 = uint64_t(value2);
    request.range_begin = uint32_t(uint64_t(range_begin) & 0xFFFFFFFFu);
    request.range_end = uint32_t(uint64_t(range_end) & 0xFFFFFFFFu);
    return int(cheat_engine->FirstSearch(request));
}

// public native int cheat_next_search(int op,long value,long value2)
jint j_cheat_next_search(JNIEnv* env, jobject, jint op, jlong value,
                         jlong value2) {
    CheatEngine* cheat_engine = engine();
    if (!cheat_engine) return int(xe::cheat::ScanStatus::kNoTitle);
    return int(cheat_engine->NextSearch(xe::cheat::CompareOp(op),
                                        uint64_t(value), uint64_t(value2)));
}

// public native void cheat_reset_search()
void j_cheat_reset_search(JNIEnv* env, jobject) {
    CheatEngine* cheat_engine = engine();
    if (cheat_engine) cheat_engine->ResetSearch();
}

// public native long[] cheat_scan_state()
jlongArray j_cheat_scan_state(JNIEnv* env, jobject) {
    jlong values[7] = {};
    CheatEngine* cheat_engine = engine();
    if (cheat_engine) {
        const xe::cheat::ScanState state = cheat_engine->GetScanState();
        values[0] = state.active ? 1 : 0;
        values[1] = int(state.type);
        values[2] = state.aligned ? 1 : 0;
        values[3] = jlong(state.count);
        values[4] = state.listable ? 1 : 0;
        values[5] = state.history ? 1 : 0;
        values[6] = jlong(state.elapsed_ms);
    }
    jlongArray out = env->NewLongArray(7);
    if (out) env->SetLongArrayRegion(out, 0, 7, values);
    return out;
}

jobjectArray make_string_array(JNIEnv* env, const std::vector<std::string>& lines) {
    jclass string_class = env->FindClass("java/lang/String");
    if (!string_class) return nullptr;
    jobjectArray out = env->NewObjectArray(jsize(lines.size()), string_class, nullptr);
    env->DeleteLocalRef(string_class);
    if (!out) return nullptr;
    for (size_t i = 0; i < lines.size(); ++i) {
        jstring line = env->NewStringUTF(lines[i].c_str());
        if (line) env->SetObjectArrayElement(out, jsize(i), line);
        env->DeleteLocalRef(line);
    }
    return out;
}

// public native String[] cheat_get_results(long offset,int count,boolean hex)
jobjectArray j_cheat_get_results(JNIEnv* env, jobject, jlong offset, jint count,
                                 jboolean hex) {
    std::vector<std::string> lines;
    CheatEngine* cheat_engine = engine();
    if (cheat_engine) {
        if (count < 0) count = 0;
        const std::vector<ResultItem> items = cheat_engine->GetResults(
            uint64_t(offset), size_t(count));
        const xe::cheat::ScanState state = cheat_engine->GetScanState();
        lines.reserve(items.size());
        const bool show_hex = hex == JNI_TRUE;
        for (const ResultItem& item : items) {
            lines.push_back(fmt::format(
                "{:08X}\t{}\t{}", item.address,
                item.has_previous ? format_value(state.type, item.previous, show_hex) : std::string("-"),
                item.readable ? format_value(state.type, item.value, show_hex) : std::string("-")));
        }
    }
    return make_string_array(env, lines);
}

// public native String[] cheat_list(boolean hex)
jobjectArray j_cheat_list(JNIEnv* env, jobject, jboolean hex) {
    std::vector<std::string> lines;
    CheatEngine* cheat_engine = engine();
    if (cheat_engine) {
        const std::vector<CheatEntry> cheats = cheat_engine->GetCheats();
        const bool show_hex = hex == JNI_TRUE;
        lines.reserve(cheats.size());
        for (const CheatEntry& entry : cheats) {
            lines.push_back(fmt::format(
                "{}\t{}\t{:08X}\t{}\t{}\t{}\t{}\t{}", entry.id, entry.name,
                entry.address, int(entry.type),
                format_value(entry.type, entry.value, show_hex),
                entry.enabled ? 1 : 0, entry.frozen ? 1 : 0,
                now_text(entry, show_hex)));
        }
    }
    return make_string_array(env, lines);
}

// public native int cheat_add(String name,long address,int type,long value,boolean enabled,boolean frozen)
// 返回新条目的 id,失败(没有游戏在运行 / 类型不对)返回 0。
jint j_cheat_add(JNIEnv* env, jobject, jstring name, jlong address, jint type,
                 jlong value, jboolean enabled, jboolean frozen) {
    CheatEngine* cheat_engine = engine();
    if (!cheat_engine) return 0;
    CheatEntry entry;
    entry.name = sanitize_name(to_std(env, name));
    entry.address = uint32_t(uint64_t(address) & 0xFFFFFFFFu);
    entry.type = ValueType(type);
    entry.value = uint64_t(value);
    entry.enabled = enabled == JNI_TRUE;
    entry.frozen = frozen == JNI_TRUE;
    const std::optional<CheatEntry> added = cheat_engine->AddCheat(entry);
    return added ? jint(added->id) : 0;
}

// public native boolean cheat_update(int id,String name,long address,int type,long value,boolean enabled,boolean frozen)
jboolean j_cheat_update(JNIEnv* env, jobject, jint id, jstring name,
                        jlong address, jint type, jlong value,
                        jboolean enabled, jboolean frozen) {
    CheatEngine* cheat_engine = engine();
    if (!cheat_engine) return JNI_FALSE;
    CheatEntry entry;
    entry.id = uint32_t(id);
    entry.name = sanitize_name(to_std(env, name));
    entry.address = uint32_t(uint64_t(address) & 0xFFFFFFFFu);
    entry.type = ValueType(type);
    entry.value = uint64_t(value);
    entry.enabled = enabled == JNI_TRUE;
    entry.frozen = frozen == JNI_TRUE;
    return cheat_engine->UpdateCheat(entry) ? JNI_TRUE : JNI_FALSE;
}

// public native boolean cheat_remove(int id)
jboolean j_cheat_remove(JNIEnv* env, jobject, jint id) {
    CheatEngine* cheat_engine = engine();
    if (!cheat_engine) return JNI_FALSE;
    return cheat_engine->RemoveCheat(uint32_t(id)) ? JNI_TRUE : JNI_FALSE;
}

// public native void cheat_remove_all()
void j_cheat_remove_all(JNIEnv* env, jobject) {
    CheatEngine* cheat_engine = engine();
    if (!cheat_engine) return;
    cheat_engine->RemoveAllCheats();
}

// public native boolean cheat_set_enabled(int id,boolean enabled)
jboolean j_cheat_set_enabled(JNIEnv* env, jobject, jint id, jboolean enabled) {
    CheatEngine* cheat_engine = engine();
    if (!cheat_engine) return JNI_FALSE;
    return cheat_engine->SetCheatEnabled(uint32_t(id), enabled == JNI_TRUE)
               ? JNI_TRUE
               : JNI_FALSE;
}

// public native boolean cheat_set_frozen(int id,boolean frozen)
jboolean j_cheat_set_frozen(JNIEnv* env, jobject, jint id, jboolean frozen) {
    CheatEngine* cheat_engine = engine();
    if (!cheat_engine) return JNI_FALSE;
    return cheat_engine->SetCheatFrozen(uint32_t(id), frozen == JNI_TRUE)
               ? JNI_TRUE
               : JNI_FALSE;
}

// public native boolean cheat_set_value(int id,long value)
jboolean j_cheat_set_value(JNIEnv* env, jobject, jint id, jlong value) {
    CheatEngine* cheat_engine = engine();
    if (!cheat_engine) return JNI_FALSE;
    return cheat_engine->SetCheatValue(uint32_t(id), uint64_t(value)) ? JNI_TRUE
                                                                      : JNI_FALSE;
}

// public native boolean cheat_write_now(int id)
jboolean j_cheat_write_now(JNIEnv* env, jobject, jint id) {
    CheatEngine* cheat_engine = engine();
    if (!cheat_engine) return JNI_FALSE;
    return cheat_engine->WriteCheatNow(uint32_t(id)) ? JNI_TRUE : JNI_FALSE;
}

// public native Long cheat_parse_value(int type,String text)
jobject j_cheat_parse_value(JNIEnv* env, jobject, jint type, jstring text) {
    if (type < 0 || type >= xe::cheat::kValueTypeCount) return nullptr;
    uint64_t value = 0;
    if (!xe::cheat::ParseValue(ValueType(type), to_std(env, text), &value)) {
        return nullptr;
    }
    return box_long(env, value);
}

// public native String cheat_format_value(int type,long value,boolean hex)
jstring j_cheat_format_value(JNIEnv* env, jobject, jint type, jlong value,
                             jboolean hex) {
    if (type < 0 || type >= xe::cheat::kValueTypeCount) return nullptr;
    return to_jstring(env, format_value(ValueType(type), uint64_t(value),
                                        hex == JNI_TRUE));
}

// public native Long cheat_read_value(long address,int type)
jobject j_cheat_read_value(JNIEnv* env, jobject, jlong address, jint type) {
    CheatEngine* cheat_engine = engine();
    if (!cheat_engine || type < 0 || type >= xe::cheat::kValueTypeCount) {
        return nullptr;
    }
    uint64_t value = 0;
    if (!cheat_engine->ReadValue(uint32_t(uint64_t(address) & 0xFFFFFFFFu),
                                 ValueType(type), &value)) {
        return nullptr;
    }
    return box_long(env, value);
}

// public native boolean cheat_write_value(long address,int type,long value)
jboolean j_cheat_write_value(JNIEnv* env, jobject, jlong address, jint type,
                             jlong value) {
    CheatEngine* cheat_engine = engine();
    if (!cheat_engine || type < 0 || type >= xe::cheat::kValueTypeCount) {
        return JNI_FALSE;
    }
    return cheat_engine->WriteValue(uint32_t(uint64_t(address) & 0xFFFFFFFFu),
                                    ValueType(type), uint64_t(value))
               ? JNI_TRUE
               : JNI_FALSE;
}

// public native String cheat_title()
jstring j_cheat_title(JNIEnv* env, jobject) {
    CheatEngine* cheat_engine = engine();
    if (!cheat_engine || !cheat_engine->title_id()) return nullptr;
    return to_jstring(env, fmt::format("{:08X}\t{}", cheat_engine->title_id(),
                                       cheat_engine->GetTitleName()));
}

}  // namespace

int register_ax360e_cheat(JNIEnv* env) {
    jclass long_class = env->FindClass("java/lang/Long");
    if (!long_class) return JNI_ERR;
    jclass long_class_global = jclass(env->NewGlobalRef(long_class));
    env->DeleteLocalRef(long_class);
    if (!long_class_global) return JNI_ERR;
    jmethodID long_ctor = env->GetMethodID(long_class_global, "<init>", "(J)V");
    if (!long_ctor) {
        env->DeleteGlobalRef(long_class_global);
        return JNI_ERR;
    }
    g_class_long = long_class_global;
    g_long_ctor = long_ctor;

    static const JNINativeMethod methods[] = {
        {"cheat_first_search", "(IIZJJJJ)I", (void*)j_cheat_first_search},
        {"cheat_next_search", "(IJJ)I", (void*)j_cheat_next_search},
        {"cheat_reset_search", "()V", (void*)j_cheat_reset_search},
        {"cheat_scan_state", "()[J", (void*)j_cheat_scan_state},
        {"cheat_get_results", "(JIZ)[Ljava/lang/String;",
         (void*)j_cheat_get_results},
        {"cheat_list", "(Z)[Ljava/lang/String;", (void*)j_cheat_list},
        {"cheat_add", "(Ljava/lang/String;JIJZZ)I", (void*)j_cheat_add},
        {"cheat_update", "(ILjava/lang/String;JIJZZ)Z", (void*)j_cheat_update},
        {"cheat_remove", "(I)Z", (void*)j_cheat_remove},
        {"cheat_remove_all", "()V", (void*)j_cheat_remove_all},
        {"cheat_set_enabled", "(IZ)Z", (void*)j_cheat_set_enabled},
        {"cheat_set_frozen", "(IZ)Z", (void*)j_cheat_set_frozen},
        {"cheat_set_value", "(IJ)Z", (void*)j_cheat_set_value},
        {"cheat_write_now", "(I)Z", (void*)j_cheat_write_now},
        {"cheat_parse_value", "(ILjava/lang/String;)Ljava/lang/Long;",
         (void*)j_cheat_parse_value},
        {"cheat_format_value", "(IJZ)Ljava/lang/String;",
         (void*)j_cheat_format_value},
        {"cheat_read_value", "(JI)Ljava/lang/Long;", (void*)j_cheat_read_value},
        {"cheat_write_value", "(JIJ)Z", (void*)j_cheat_write_value},
        {"cheat_title", "()Ljava/lang/String;", (void*)j_cheat_title},
    };
    jclass clazz = env->FindClass("aenu/ax360e/Emulator");
    if (!clazz) return JNI_ERR;
    return env->RegisterNatives(clazz, methods,
                                sizeof(methods) / sizeof(methods[0]));
}
