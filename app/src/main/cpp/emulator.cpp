// SPDX-License-Identifier: WTFPL

#include "emulator.h"
#include <android/log.h>
#include <fstream>
#include <jni.h>
#include <thread>

#include "xenia/ui/windowed_app.h"

namespace ae{
    extern std::unique_ptr<xe::ui::WindowedApp> g_windowed_app;
    void ime_input(const char* text,bool done);
}

#define LOG_TAG "Emulator_Config"
#define LOGE(...) {      \
    __android_log_print(ANDROID_LOG_ERROR, LOG_TAG,"%s : %d",__FILE__,__LINE__);\
	__android_log_print(ANDROID_LOG_ERROR, LOG_TAG,__VA_ARGS__);\
}

#define CFG_TYPE_TOML 1
#define CFG_TYPE_YAML 0

#if CFG_TYPE_YAML
#include "yaml-cpp/yaml.h"

static_assert(sizeof(YAML::Node*)==8,"");

static YAML::Node* j_open_config_str(JNIEnv* env,jobject self,jstring jconfig_str){
    jboolean is_copy=false;
    const char* config_str=env->GetStringUTFChars(jconfig_str,&is_copy);
    std::istringstream config_stream(config_str);
    YAML::Node* config_node = new YAML::Node(YAML::Load(config_stream));
    env->ReleaseStringUTFChars(jconfig_str,config_str);
    return config_node;
}

static jstring j_close_config_str(JNIEnv* env,jobject self,YAML::Node* config_node){
    YAML::Emitter out;
    out << *config_node;
    jboolean is_copy=false;

    jstring result=env->NewStringUTF(out.c_str());
    delete config_node;
    return result;
}

static YAML::Node* j_open_config_file(JNIEnv* env,jobject self,jstring config_path){
    jboolean is_copy=false;
    const char* path=env->GetStringUTFChars(config_path,&is_copy);

    YAML::Node* config_node = new YAML::Node(YAML::LoadFile(path));
    env->ReleaseStringUTFChars(config_path,path);
    return config_node;
}

static jstring j_load_config_entry(JNIEnv* env,jobject self,YAML::Node* config_node,jstring tag){
    jboolean is_copy=false;
    const char* tag_cstr=env->GetStringUTFChars(tag,&is_copy);
    std::string  tag_str(tag_cstr);
    env->ReleaseStringUTFChars(tag,tag_cstr);
    size_t pos=tag_str.find('|');
    std::string  parent=tag_str.substr(0,pos);
    std::string  child=tag_str.substr(pos+1);

    switch(std::count(child.begin(),child.end(),'|')){
        case 0: {
            YAML::Node node=(*config_node)[parent][child];
            if(node.IsDefined())
                return env->NewStringUTF(node.as<std::string>().c_str());
        }
            break;
        case 1:{
            pos=child.find('|');
            std::string child2=child.substr(pos+1);
            child=child.substr(0,pos);

            YAML::Node node=(*config_node)[parent][child][child2];
            if(node.IsDefined())
                return env->NewStringUTF(node.as<std::string>().c_str());
        }
            break;

        case 2:{

            pos=child.find('|');
            std::string child2=child.substr(pos+1);
            child=child.substr(0,pos);
            pos=child2.find('|');
            std::string child3=child2.substr(pos+1);
            child2=child2.substr(0,pos);

            YAML::Node node=(*config_node)[parent][child][child2][child3];
            if(node.IsDefined())
                return env->NewStringUTF(node.as<std::string>().c_str());
        }
            break;

        default:
            LOGE("load_config_entry fail %s,level too deep",tag_str.c_str());
            break;
    }
    return NULL;
}


static jobjectArray j_load_config_entry_ty_arr(JNIEnv* env,jobject self,YAML::Node* config_node,jstring tag){
    jboolean is_copy=false;
    const char* tag_cstr=env->GetStringUTFChars(tag,&is_copy);
    std::string  tag_str(tag_cstr);
    env->ReleaseStringUTFChars(tag,tag_cstr);
    size_t pos=tag_str.find('|');
    std::string  parent=tag_str.substr(0,pos);
    std::string  child=tag_str.substr(pos+1);

    switch(std::count(child.begin(),child.end(),'|')){
        case 0: {
            YAML::Node node=(*config_node)[parent][child];
            if(node.IsDefined()) {
                std::vector<std::string> v=node.as<std::vector<std::string>>();
                jobjectArray arr=env->NewObjectArray(v.size(),env->FindClass("java/lang/String"),NULL);
                for(size_t i=0;i<v.size();i++){
                    env->SetObjectArrayElement(arr,i,env->NewStringUTF(v[i].c_str()));
                }
                return arr;
            }
        }

            break;

        default:
            LOGE("load_config_entry fail %s,level too deep",tag_str.c_str());
            break;
    }
    return NULL;
}

static void j_save_config_entry(JNIEnv* env,jobject self,YAML::Node* config_node,jstring tag,jstring val){

    jboolean is_copy=false;
    const char* tag_cstr=env->GetStringUTFChars(tag,&is_copy);
    std::string  tag_str(tag_cstr);
    env->ReleaseStringUTFChars(tag,tag_cstr);
    size_t pos=tag_str.find('|');
    std::string  parent=tag_str.substr(0,pos);
    std::string  child=tag_str.substr(pos+1);
    const char* val_cstr=env->GetStringUTFChars(val,&is_copy);

    switch(std::count(child.begin(),child.end(),'|')){
        case 0: {
            (*config_node)[parent][child] = std::string(val_cstr);
        }
            break;
        case 1:{
            pos=child.find('|');
            std::string child2=child.substr(pos+1);
            child=child.substr(0,pos);
            (*config_node)[parent][child][child2]=std::string(val_cstr);
        }
            break;

        case 2:{

            pos=child.find('|');
            std::string child2=child.substr(pos+1);
            child=child.substr(0,pos);
            pos=child2.find('|');
            std::string child3=child2.substr(pos+1);
            child2=child2.substr(0,pos);
            (*config_node)[parent][child][child2][child3]=std::string(val_cstr);
        }
            break;

        default:
            LOGE("save_config_entry fail %s,level too deep",tag_str.c_str());
            break;
    }

    env->ReleaseStringUTFChars(val,val_cstr);
}


static void j_save_config_entry_ty_arr(JNIEnv* env,jobject self,YAML::Node* config_node,jstring tag,jobjectArray val) {

    jboolean is_copy = false;
    const char *tag_cstr = env->GetStringUTFChars(tag, &is_copy);
    std::string tag_str(tag_cstr);
    env->ReleaseStringUTFChars(tag, tag_cstr);
    size_t pos = tag_str.find('|');
    std::string parent = tag_str.substr(0, pos);
    std::string child = tag_str.substr(pos + 1);

    switch (std::count(child.begin(), child.end(), '|')) {
        case 0: {
            std::vector<std::string> v;
            for (int i = 0; i < env->GetArrayLength(val); i++) {
                jstring jstr = (jstring) env->GetObjectArrayElement(val, i);
                const char *str = env->GetStringUTFChars(jstr, &is_copy);
                v.push_back(std::string(str));
                env->ReleaseStringUTFChars(jstr, str);
            }
            (*config_node)[parent][child] = v;
        }
            break;


        default:
        LOGE("save_config_entry fail %s,level too deep",tag_str.c_str());
            break;
    }
}
static void j_close_config_file(JNIEnv* env,jobject self,YAML::Node* config_node,jstring config_path){
    YAML::Emitter out;
    out << *config_node;
    jboolean is_copy=false;
    const char* path=env->GetStringUTFChars(config_path,&is_copy);
    std::ofstream fout(path);
    fout << out.c_str();
    fout.close();
    env->ReleaseStringUTFChars(config_path,path);
    delete config_node;
}
#elif CFG_TYPE_TOML
#include "tomlplusplus/include/toml++/toml.hpp"

static toml::table* j_open_config_str(JNIEnv* env, jobject self, jstring jconfig_str) {
    jboolean is_copy = false;
    const char* config_str = env->GetStringUTFChars(jconfig_str, &is_copy);

    try {
        toml::table* config_table = new toml::table(toml::parse(config_str));
        env->ReleaseStringUTFChars(jconfig_str, config_str);
        return config_table;
    } catch (const toml::parse_error& e) {
        LOGE("open_config_str parse error: %s", e.what());
        env->ReleaseStringUTFChars(jconfig_str, config_str);
        return nullptr;
    }
}

static jstring j_close_config_str(JNIEnv* env, jobject self, toml::table* config_table) {
    if (!config_table) {
        return env->NewStringUTF("{}");
    }

    std::ostringstream out;
    out << *config_table;
    delete config_table;

    return env->NewStringUTF(out.str().c_str());
}

static toml::table* j_open_config_file(JNIEnv* env, jobject self, jstring config_path) {
    jboolean is_copy = false;
    const char* path = env->GetStringUTFChars(config_path, &is_copy);

    try {
        toml::table* config_table = new toml::table(toml::parse_file(path));
        env->ReleaseStringUTFChars(config_path, path);
        return config_table;
    } catch (const toml::parse_error& e) {
        LOGE("open_config_file parse error: %s", e.what());
        env->ReleaseStringUTFChars(config_path, path);
        return nullptr;
    }
}

// Split "GPU|Debug|key" into ["GPU","Debug","key"] so nested TOML tables
// (e.g. [GPU.Debug]) can be addressed from the settings UI.
static std::vector<std::string> split_config_tag(const std::string& tag) {
    std::vector<std::string> parts;
    size_t start = 0;
    while (true) {
        size_t pos = tag.find('|', start);
        if (pos == std::string::npos) {
            parts.push_back(tag.substr(start));
            break;
        }
        parts.push_back(tag.substr(start, pos - start));
        start = pos + 1;
    }
    return parts;
}

static jstring j_load_config_entry(JNIEnv* env, jobject self, toml::table* config_table, jstring tag) {
    if (!config_table) {
        return NULL;
    }

    jboolean is_copy = false;
    const char* tag_cstr = env->GetStringUTFChars(tag, &is_copy);
    std::string tag_str(tag_cstr);
    env->ReleaseStringUTFChars(tag, tag_cstr);

    std::vector<std::string> parts = split_config_tag(tag_str);
    if (parts.size() < 2) {
        return NULL;
    }

    // Walk nested tables for all segments except the last one (the value key).
    toml::table* table = config_table;
    for (size_t i = 0; i + 1 < parts.size(); i++) {
        toml::node* table_node_ptr = table->get(parts[i]);
        if (!table_node_ptr || !table_node_ptr->is_table()) {
            return NULL;
        }
        table = table_node_ptr->as_table();
    }
    toml::node* value_node = table->get(parts.back());
    if (!value_node) {
        return NULL;
    }

    if (value_node->is_boolean()) {
        bool val = *value_node->value<bool>();
        std::string val_str = val ? "true" : "false";
        LOGE("load_config_entry Z %s %s", tag_str.c_str(), val_str.c_str());
        return env->NewStringUTF(val_str.c_str());
    }
    else if (value_node->is_integer()) {
        int64_t val = *value_node->value<int64_t>();
        std::string val_str = std::to_string(val);
        LOGE("load_config_entry I %s %s", tag_str.c_str(), val_str.c_str());
        return env->NewStringUTF(val_str.c_str());
    }
    else if (value_node->is_floating_point()) {
        double val = *value_node->value<double>();
        std::string val_str = std::to_string(val);
        LOGE("load_config_entry F %s %s", tag_str.c_str(), val_str.c_str());
        return env->NewStringUTF(val_str.c_str());
    }
    else if (value_node->is_string()) {
        std::string val = *value_node->value<std::string>();
        LOGE("load_config_entry S %s %s", tag_str.c_str(), val.c_str());
        return env->NewStringUTF(val.c_str());
    }

    return NULL;
}
static jobjectArray j_load_config_entry_ty_arr(JNIEnv* env, jobject self, toml::table* config_table, jstring tag) {
    return NULL;
}
static void j_save_config_entry(JNIEnv* env, jobject self, toml::table* config_table, jstring tag, jstring val) {
    if (!config_table) {
        return;
    }

    jboolean is_copy = false;
    const char* tag_cstr = env->GetStringUTFChars(tag, &is_copy);
    const char* val_cstr = env->GetStringUTFChars(val, &is_copy);
    std::string tag_str(tag_cstr);
    std::string val_str(val_cstr);
    env->ReleaseStringUTFChars(tag, tag_cstr);
    env->ReleaseStringUTFChars(val, val_cstr);

    std::vector<std::string> parts = split_config_tag(tag_str);
    if (parts.size() < 2) {
        return;
    }

    // Walk/create nested tables for all segments except the last one.
    toml::table* table = config_table;
    for (size_t i = 0; i + 1 < parts.size(); i++) {
        toml::node* table_node_ptr = table->get(parts[i]);
        if (table_node_ptr && table_node_ptr->is_table()) {
            table = table_node_ptr->as_table();
        } else {
            auto result = table->emplace<toml::table>(parts[i]);
            table = result.first->second.as_table();
        }
    }
    const std::string& key_name = parts.back();

    auto is_float_number = [](const std::string& str) {
        if(std::count(str.begin(), str.end(), '.')!=1) return false;
        try{
            std::stof(str);
            return true;
        }
        catch(...){
            return false;
        }
    };

    auto is_int_number = [](const std::string& str) {
        if(str.empty()) return false;
        if(str.length()>1&&str[0]=='-')
            return std::all_of(str.begin()+1, str.end(), [](char c) {
                return std::isdigit(c);
            });
        else
            return std::all_of(str.begin(), str.end(), [](char c) {
                return std::isdigit(c);
            });
    };

    if (val_str == "true" || val_str == "false") {
        LOGE("save_config_entry Z %s %s", tag_str.c_str(), val_str.c_str());
        table->insert_or_assign(key_name, val_str == "true");
    }
    else if (is_float_number(val_str)) {
        LOGE("save_config_entry F %s %s", tag_str.c_str(), val_str.c_str());
        table->insert_or_assign(key_name, std::stod(val_str));
    }
    else if (is_int_number(val_str)) {
        LOGE("save_config_entry I %s %s", tag_str.c_str(), val_str.c_str());
        try {
            table->insert_or_assign(key_name, std::stoi(val_str));
        } catch (...) {
            table->insert_or_assign(key_name, val_str);
        }
    }
    else {
        LOGE("save_config_entry S %s %s", tag_str.c_str(), val_str.c_str());
        table->insert_or_assign(key_name, val_str);
    }
}
static void j_save_config_entry_ty_arr(JNIEnv* env, jobject self, toml::table* config_table, jstring tag, jobjectArray val) {
}

static jint j_load_config_tab_arr_size(JNIEnv* env, jobject self, toml::table* config_table, jstring tag) {
    if (!config_table) return 0;

    jboolean is_copy = false;
    const char* tag_cstr = env->GetStringUTFChars(tag, &is_copy);
    std::string tag_str(tag_cstr);
    env->ReleaseStringUTFChars(tag, tag_cstr);

    toml::node* node = config_table->get(tag_str);
    if (!node || !node->is_array()) return 0;

    toml::array* arr = node->as_array();
    return (jint)arr->size();
}

static jstring j_load_config_tab_arr_entry(JNIEnv* env, jobject self, toml::table* config_table, jstring tag, jint index) {
    if (!config_table) return NULL;

    jboolean is_copy = false;
    const char* tag_cstr = env->GetStringUTFChars(tag, &is_copy);
    std::string tag_str(tag_cstr);
    env->ReleaseStringUTFChars(tag, tag_cstr);

    size_t pipe_pos = tag_str.find('|');
    std::string arr_name = tag_str.substr(0, pipe_pos);
    std::string key_name = tag_str.substr(pipe_pos + 1);

    toml::node* arr_node = config_table->get(arr_name);
    if (!arr_node || !arr_node->is_array()) return NULL;

    toml::array* arr = arr_node->as_array();
    if (index < 0 || (size_t)index >= arr->size()) return NULL;

    toml::table* entry_table = (*arr)[index].as_table();
    if (!entry_table) return NULL;

    size_t sub_pipe = key_name.find('|');
    if (sub_pipe != std::string::npos) {
        std::string sub_arr_name = key_name.substr(0, sub_pipe);
        std::string sub_key_name = key_name.substr(sub_pipe + 1);

        toml::node* sub_arr_node = entry_table->get(sub_arr_name);
        if (!sub_arr_node || !sub_arr_node->is_array()) return NULL;
        toml::array* sub_arr = sub_arr_node->as_array();
        if (sub_arr->empty()) return NULL;

        size_t sub_pipe2 = sub_key_name.find('|');
        if (sub_pipe2 != std::string::npos) {
            int sub_idx = std::stoi(sub_key_name.substr(0, sub_pipe2));
            std::string field = sub_key_name.substr(sub_pipe2 + 1);
            if (sub_idx < 0 || (size_t)sub_idx >= sub_arr->size()) return NULL;
            toml::table* sub_entry = (*sub_arr)[sub_idx].as_table();
            if (!sub_entry) return NULL;
            toml::node* val_node = sub_entry->get(field);
            if (!val_node) return NULL;
            if (val_node->is_integer()) {
                int64_t val = *val_node->value<int64_t>();
                char buf[32];
                snprintf(buf, sizeof(buf), "0x%llx", (unsigned long long)val);
                return env->NewStringUTF(buf);
            }
            if (val_node->is_string()) return env->NewStringUTF(val_node->value<std::string>()->c_str());
            return NULL;
        }
        return NULL;
    }

    toml::node* val_node = entry_table->get(key_name);
    if (!val_node) return NULL;

    if (val_node->is_boolean()) {
        bool val = *val_node->value<bool>();
        return env->NewStringUTF(val ? "true" : "false");
    }
    else if (val_node->is_integer()) {
        int64_t val = *val_node->value<int64_t>();
        std::string val_str = std::to_string(val);
        return env->NewStringUTF(val_str.c_str());
    }
    else if (val_node->is_string()) {
        std::string val = *val_node->value<std::string>();
        return env->NewStringUTF(val.c_str());
    }

    return NULL;
}

static void j_save_config_tab_arr_entry(JNIEnv* env, jobject self, toml::table* config_table, jstring tag, jint index, jstring val) {
    if (!config_table) return;

    jboolean is_copy = false;
    const char* tag_cstr = env->GetStringUTFChars(tag, &is_copy);
    const char* val_cstr = env->GetStringUTFChars(val, &is_copy);
    std::string tag_str(tag_cstr);
    std::string val_str(val_cstr);
    env->ReleaseStringUTFChars(tag, tag_cstr);
    env->ReleaseStringUTFChars(val, val_cstr);

    size_t pipe_pos = tag_str.find('|');
    std::string arr_name = tag_str.substr(0, pipe_pos);
    std::string key_name = tag_str.substr(pipe_pos + 1);

    toml::node* arr_node = config_table->get(arr_name);
    if (!arr_node || !arr_node->is_array()) return;

    toml::array* arr = arr_node->as_array();
    if (index < 0 || (size_t)index >= arr->size()) return;

    toml::table* entry_table = (*arr)[index].as_table();
    if (!entry_table) return;

    if (val_str == "true" || val_str == "false") {
        entry_table->insert_or_assign(key_name, val_str == "true");
    } else {
        entry_table->insert_or_assign(key_name, val_str);
    }
}

static void j_close_config_file(JNIEnv* env, jobject self, toml::table* config_table, jstring config_path) {
    if (!config_table) {
        return;
    }

    jboolean is_copy = false;
    const char* path = env->GetStringUTFChars(config_path, &is_copy);

    std::ofstream fout(path);
    if (fout.is_open()) {
        fout << *config_table;
        fout.close();
    }

    env->ReleaseStringUTFChars(config_path, path);
    delete config_table;
}

#else
#error "CFG_TYPE_XXX not defined"
#endif

int register_Emulator$Config(JNIEnv* env){

    static const JNINativeMethod methods[] = {

            { "native_open_config", "(Ljava/lang/String;)J", (void *) j_open_config_str },
            { "native_close_config", "(J)Ljava/lang/String;", (void *) j_close_config_str },
            { "native_open_config_file", "(Ljava/lang/String;)J", (void *) j_open_config_file },
            { "native_load_config_entry", "(JLjava/lang/String;)Ljava/lang/String;", (void *) j_load_config_entry },
            { "native_load_config_entry_ty_arr", "(JLjava/lang/String;)[Ljava/lang/String;", (void *) j_load_config_entry_ty_arr },
            { "native_save_config_entry", "(JLjava/lang/String;Ljava/lang/String;)V", (void *) j_save_config_entry },
            { "native_save_config_entry_ty_arr", "(JLjava/lang/String;[Ljava/lang/String;)V", (void *) j_save_config_entry_ty_arr },
            { "native_close_config_file", "(JLjava/lang/String;)V", (void *) j_close_config_file },
            { "native_load_config_tab_arr_size", "(JLjava/lang/String;)I", (void *) j_load_config_tab_arr_size },
            { "native_load_config_tab_arr_entry", "(JLjava/lang/String;I)Ljava/lang/String;", (void *) j_load_config_tab_arr_entry },
            { "native_save_config_tab_arr_entry", "(JLjava/lang/String;ILjava/lang/String;)V", (void *) j_save_config_tab_arr_entry },
    };
    jclass clazz = env->FindClass("aenu/emulator/Emulator$Config");
    return env->RegisterNatives(clazz,methods, sizeof(methods)/sizeof(methods[0]));
}

//public native void setup_game_path(String path);
//public native void setup_game_path(Emulator.Path path);
static void j_setup_game_path(JNIEnv* env,jobject self,jobject path ){

    jclass path_cls;
    if(env->IsInstanceOf(path,path_cls=env->FindClass("aenu/emulator/Emulator$Path"))){
        jfieldID f_fd  = env->GetFieldID(path_cls, "fd", "I");
        ae::boot_game_fd=env->GetIntField(path, f_fd);
        if(ae::boot_game_fd!=-1)
            ae::boot_type=ae::BOOT_TYPE_WITH_FD;
        else{
            jfieldID f_uri  = env->GetFieldID(path_cls, "uri", "Ljava/lang/String;");
            ae::boot_game_uri=std::string(env->GetStringUTFChars(reinterpret_cast<jstring>(env->GetObjectField(path, f_uri)), nullptr));
            ae::boot_type=ae::BOOT_TYPE_WITH_URI;
        }
    }
    else if(env->IsInstanceOf(path,path_cls=env->FindClass("java/lang/String"))){
        const char*  _path = env->GetStringUTFChars(reinterpret_cast<jstring>(path), nullptr);
        ae::boot_type=ae::BOOT_TYPE_WITH_PATH;
        ae::boot_game_path=std::string(_path);
        env->ReleaseStringUTFChars(reinterpret_cast<jstring>(path), _path);
    }
}

static void j_boot(JNIEnv* env,jobject self){
    std::thread(ae::main_thr).detach();
}

static void j_change_surface(JNIEnv* env,jobject self,jint w,jint h){
    ae::window_width=w;
    ae::window_height=h;
    ae::surface_changed();
}

static void j_surface_changed(JNIEnv* env,jobject self){
    ae::surface_changed();
}

static void j_setup_surface(JNIEnv* env,jobject self,jobject surface){

    if(surface) {
        if(ae::window){
            ANativeWindow_release(ae::window);
            ae::window=nullptr;}
        ae::window=ANativeWindow_fromSurface(env,surface);
        ae::window_width=ANativeWindow_getWidth(ae::window);
        ae::window_height=ANativeWindow_getHeight(ae::window);
        // Undo the safe-detach state (paint gate + parked CP).
        ae::attach_surface_ready();
    } else {
        // Never release the window with a present potentially in
        // flight: presenting into a released ANativeWindow wedges the xenia
        // UI thread in the Vulkan driver forever.
        ae::detach_surface_safe();
    }
}

static void j_key_event(JNIEnv* env,jobject self,jint key_code,jboolean pressed,jint value){
    ae::key_event(key_code,pressed,value);
}

static void j_ime_input(JNIEnv* env,jobject self,jstring text,jboolean done){
    const char* text_cstr=text?env->GetStringUTFChars(text,nullptr):"";
    ae::ime_input(text_cstr,done);
    if(text)
        env->ReleaseStringUTFChars(text,text_cstr);
}

static void j_pause(JNIEnv* env,jobject self){
    ae::pause();
}

static void j_resume(JNIEnv* env,jobject self){
    ae::resume();
}

static jboolean j_is_running(JNIEnv* env,jobject self){
    return ae::is_running();
}

static jboolean j_is_paused(JNIEnv* env,jobject self){
    return ae::is_paused();
}

static void j_quit(JNIEnv* env,jobject self){
    ae::quit();
}

// savestate
static jboolean j_save_state(JNIEnv* env,jobject self,jstring path){
    const char* c=path?env->GetStringUTFChars(path,nullptr):"";
    bool ok=ae::save_state(std::string(c));
    if(path) env->ReleaseStringUTFChars(path,c);
    return ok?JNI_TRUE:JNI_FALSE;
}

static jboolean j_load_state(JNIEnv* env,jobject self,jstring path){
    const char* c=path?env->GetStringUTFChars(path,nullptr):"";
    bool ok=ae::load_state(std::string(c));
    if(path) env->ReleaseStringUTFChars(path,c);
    return ok?JNI_TRUE:JNI_FALSE;
}

static jint j_state_phase(JNIEnv* env,jobject self){
    return ae::state_phase();
}

int register_Emulator(JNIEnv* env){
    static const JNINativeMethod methods[] = {
            { "setup_game_path", "(Ljava/lang/String;)V", (void *) j_setup_game_path },
            { "setup_game_path", "(Laenu/emulator/Emulator$Path;)V", (void *) j_setup_game_path },
            { "setup_surface", "(Landroid/view/Surface;)V", (void *) j_setup_surface },
            { "boot", "()V", (void *) j_boot },
            { "key_event", "(IZI)V", (void *) j_key_event },
            { "ime_input", "(Ljava/lang/String;Z)V", (void *) j_ime_input },
            { "quit", "()V", (void *) j_quit },
            { "is_running", "()Z", (void *) j_is_running },
            { "is_paused", "()Z", (void *) j_is_paused },
            { "pause", "()V", (void *) j_pause },
            { "resume", "()V", (void *) j_resume },
            { "change_surface", "(II)V", (void *) j_change_surface },
            { "surface_changed", "()V", (void *) j_surface_changed },
            { "save_state", "(Ljava/lang/String;)Z", (void *) j_save_state },
            { "load_state", "(Ljava/lang/String;)Z", (void *) j_load_state },
            { "state_phase", "()I", (void *) j_state_phase },
    };
    return env->RegisterNatives(env->FindClass("aenu/emulator/Emulator"),methods, sizeof(methods)/sizeof(methods[0]));
}