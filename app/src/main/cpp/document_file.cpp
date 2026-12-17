// SPDX-License-Identifier: WTFPL

#include "document_file.h"
#include <android/log.h>
#include "emulator_ax360e.h"
#include "xenia/base/logging.h"

#define LOG_TAG "DocumentFileJNI"
#define LOGE(...) __android_log_print(ANDROID_LOG_ERROR, LOG_TAG, __VA_ARGS__)


DocumentFile::DocumentFile(JavaVM *vm, jobject documentFileObj)
        : jvm_(vm) {
    JNIEnv *env = get_env(jvm_);
    documentFileObj_ = env->NewGlobalRef(documentFileObj);
}

DocumentFile::~DocumentFile() {
    if (documentFileObj_ != nullptr) {
        JNIEnv *env = get_env(jvm_);
        env->DeleteGlobalRef(documentFileObj_);
        documentFileObj_ = nullptr;
    }
}

//
JNIEnv* DocumentFile::get_env(JavaVM *vm){
    JNIEnv* env = nullptr;
    int status = vm->GetEnv((void**)&env, JNI_VERSION_1_6);
    if (status == JNI_EDETACHED) {
        vm->AttachCurrentThread(&env, nullptr);
        //pthread_cleanup_push([](void* arg) {
        //    jvm_->DetachCurrentThread();
        //}, nullptr);
    }
    return env;
}
static std::unique_ptr<DocumentFile> _find_file_in_tree(JNIEnv *env, std::unique_ptr<DocumentFile>& dir, jobject uri) {
    std::vector<std::unique_ptr<DocumentFile>> files = dir->listFiles();
    // 先比完当前层再进子目录,避免找到根目录下的 .data 目录前把所有子目录都扫一遍。
    for (auto& df : files) {
        jobject dfUri = df->getUri();
        if (dfUri != nullptr) {
            jclass uriClass = env->GetObjectClass(dfUri);
            jmethodID equalsMethod = env->GetMethodID(uriClass, "equals", "(Ljava/lang/Object;)Z");
            bool eq = (equalsMethod != nullptr && env->CallBooleanMethod(dfUri, equalsMethod, uri));
            if (env->ExceptionCheck()) {
                env->ExceptionClear();
                eq = false;
            }
            env->DeleteLocalRef(uriClass);
            env->DeleteLocalRef(dfUri);
            if (eq) {
                return std::move(df);
            }
        }
    }

    for (auto& df : files) {
        if (df->isDirectory()) {
            std::unique_ptr<DocumentFile> found = _find_file_in_tree(env, df, uri);
            if (found != nullptr) {
                return found;
            }
        }
    }

    return nullptr;
}

static bool _document_exists(JNIEnv *env, jobject documentFileObj) {
    jclass documentFileClass = env->GetObjectClass(documentFileObj);
    jmethodID existsMethod = env->GetMethodID(documentFileClass, "exists", "()Z");
    if (existsMethod == nullptr) {
        env->ExceptionClear();
        env->DeleteLocalRef(documentFileClass);
        return false;
    }
    bool exists = env->CallBooleanMethod(documentFileObj, existsMethod);
    if (env->ExceptionCheck()) {
        env->ExceptionClear();
        exists = false;
    }
    env->DeleteLocalRef(documentFileClass);
    return exists;
}

// 用 fromSingleUri 按完整 URI 构造文档并检查是否存在。
// 注意:项目依赖的 documentfile 1.0.0 里 fromTreeUri 会丢掉 document 段只指回根目录,不能用。
// fromSingleUri 保留完整 URI,exists / getName / open_fd 都正常,只有 listFiles / getParentFile 不支持。
static std::unique_ptr<DocumentFile> _from_single_uri(JavaVM *vm, JNIEnv *env, jobject uri) {
    if (uri == nullptr || g_context == nullptr || g_class_DocumentFile == nullptr) {
        return nullptr;
    }

    jmethodID fromSingleMethod = env->GetStaticMethodID(g_class_DocumentFile, "fromSingleUri",
            "(Landroid/content/Context;Landroid/net/Uri;)Landroidx/documentfile/provider/DocumentFile;");
    if (fromSingleMethod == nullptr) {
        env->ExceptionClear();
        return nullptr;
    }

    jobject documentFileObj = env->CallStaticObjectMethod(g_class_DocumentFile,
            fromSingleMethod, g_context, uri);
    if (env->ExceptionCheck()) {
        env->ExceptionClear();
        return nullptr;
    }
    if (documentFileObj == nullptr) {
        return nullptr;
    }
    bool exists = _document_exists(env, documentFileObj);
    if (!exists) {
        env->DeleteLocalRef(documentFileObj);
        return nullptr;
    }
    // 构造函数里已经建了全局引用。
    std::unique_ptr<DocumentFile> file = std::make_unique<DocumentFile>(vm, documentFileObj);
    env->DeleteLocalRef(documentFileObj);
    return file;
}

// 按游戏列表给的 URI 找文档;找不到(含文件已被删/移走)返回 nullptr,调用方必须判空。
std::unique_ptr<DocumentFile> DocumentFile::find(JavaVM *vm,jobject uri) {
    if (uri == nullptr) {
        return nullptr;
    }

    JNIEnv *env = get_env(vm);
    // 先用单文档直接查存在性:目录被改名/移动或无 .data 子目录时立刻返回 nullptr,不再遍历整棵树。
    std::unique_ptr<DocumentFile> single = _from_single_uri(vm, env, uri);
    if (single == nullptr) {
        return nullptr;
    }

    // 非目录且非 .xex(即 ISO / ZAR / STFS 容器文件)只需要 getName 与 open_fd,直接返回即可;
    // 目录(GOD 的 .data 需 listFiles)与 .xex(需 getParentFile)仍从目录树取 TreeDocumentFile。
    if (!single->isDirectory()) {
        std::string name = single->getName();
        if (!name.ends_with(".xex")) {
            return single;
        }
    }

    if (g_doocument_file_tree == nullptr) {
        return nullptr;
    }

    std::unique_ptr<DocumentFile> rootDocFile=std::make_unique<DocumentFile>(vm, g_doocument_file_tree);
    std::unique_ptr<DocumentFile> found = _find_file_in_tree(env, rootDocFile, uri);
    if (found == nullptr || !found->exists()) {
        return nullptr;
    }
    return found;
}

std::unique_ptr<DocumentFile> DocumentFile::clone(std::unique_ptr<DocumentFile>& file){
    if (!file || file->documentFileObj_ == nullptr) {
        return nullptr;
    }
    return std::make_unique<DocumentFile>(file->jvm_, file->documentFileObj_);
}

bool DocumentFile::exists() const {
    JNIEnv *env_ = get_env(jvm_);
    jclass documentFileClass = env_->GetObjectClass(documentFileObj_);
    jmethodID existsMethod = env_->GetMethodID(documentFileClass, "exists", "()Z");

    if (existsMethod == nullptr) {
        LOGE("Cannot find exists method");
        return false;
    }

    return env_->CallBooleanMethod(documentFileObj_, existsMethod);
}

std::unique_ptr<DocumentFile> DocumentFile::getParentFile() const{
    JNIEnv *env_ = get_env(jvm_);
    jclass documentFileClass = env_->GetObjectClass(documentFileObj_);
    jmethodID getParentFileMethod = env_->GetMethodID(documentFileClass, "getParentFile",
                                                      "()Landroidx/documentfile/provider/DocumentFile;");
    if (getParentFileMethod == nullptr) {
        LOGE("Cannot find getParentFile method");
        return nullptr;
    }
    jobject parentFileObj = env_->CallObjectMethod(documentFileObj_, getParentFileMethod);
    if (env_->ExceptionCheck()) {
        env_->ExceptionClear();
        return nullptr;
    }
    if (parentFileObj == nullptr) {
        return nullptr;
    }
    std::unique_ptr<DocumentFile> parentFile = std::make_unique<DocumentFile>(jvm_, parentFileObj);
    env_->DeleteLocalRef(parentFileObj);
    return parentFile;
}
std::string DocumentFile::getName() const {
    JNIEnv *env_ = get_env(jvm_);
    jclass documentFileClass = env_->GetObjectClass(documentFileObj_);
    jmethodID getNameMethod = env_->GetMethodID(documentFileClass, "getName",
                                                "()Ljava/lang/String;");

    if (getNameMethod == nullptr) {
        LOGE("Cannot find getName method");
        return "";
    }

    jstring nameStr = (jstring) env_->CallObjectMethod(documentFileObj_, getNameMethod);
    if (nameStr == nullptr) {
        return "";
    }

    const char *nameChars = env_->GetStringUTFChars(nameStr, nullptr);
    std::string name(nameChars);
    env_->ReleaseStringUTFChars(nameStr, nameChars);
    env_->DeleteLocalRef(nameStr);

    return name;
}

bool DocumentFile::isDirectory() const {
    JNIEnv *env_ = get_env(jvm_);
    jclass documentFileClass = env_->GetObjectClass(documentFileObj_);
    jmethodID isDirectoryMethod = env_->GetMethodID(documentFileClass, "isDirectory", "()Z");

    if (isDirectoryMethod == nullptr) {
        LOGE("Cannot find isDirectory method");
        return false;
    }

    return env_->CallBooleanMethod(documentFileObj_, isDirectoryMethod);
}

bool DocumentFile::isFile() const {
    JNIEnv *env_ = get_env(jvm_);
    jclass documentFileClass = env_->GetObjectClass(documentFileObj_);
    jmethodID isFileMethod = env_->GetMethodID(documentFileClass, "isFile", "()Z");

    if (isFileMethod == nullptr) {
        LOGE("Cannot find isFile method");
        return false;
    }

    return env_->CallBooleanMethod(documentFileObj_, isFileMethod);
}

jobject DocumentFile::getUri() const {
    JNIEnv *env_ = get_env(jvm_);
    jclass documentFileClass = env_->GetObjectClass(documentFileObj_);
    jmethodID getUriMethod = env_->GetMethodID(documentFileClass, "getUri",
                                               "()Landroid/net/Uri;");

    if (getUriMethod == nullptr) {
        LOGE("Cannot find getUri method");
        return nullptr;
    }

    return env_->CallObjectMethod(documentFileObj_, getUriMethod);
}

std::vector<std::unique_ptr<DocumentFile>> DocumentFile::listFiles() const{
    JNIEnv *env_ = get_env(jvm_);
    jclass documentFileClass = env_->GetObjectClass(documentFileObj_);
    jmethodID listFilesMethod = env_->GetMethodID(
            documentFileClass,
            "listFiles",
            "()[Landroidx/documentfile/provider/DocumentFile;"
    );

    if (listFilesMethod == nullptr) {
        LOGE("Cannot find listFiles method");
        return std::vector<std::unique_ptr<DocumentFile>>();
    }

    jobjectArray filesArray = (jobjectArray) env_->CallObjectMethod(documentFileObj_,
                                                                    listFilesMethod);
    if (filesArray == nullptr) {
        return std::vector<std::unique_ptr<DocumentFile>>();
    }

    jsize length = env_->GetArrayLength(filesArray);
    std::vector<std::unique_ptr<DocumentFile>> result;

    for (jsize i = 0; i < length; i++) {
        jobject fileObj = env_->GetObjectArrayElement(filesArray, i);
        if (fileObj != nullptr) {
            std::unique_ptr<DocumentFile> docFile = std::make_unique<DocumentFile>(jvm_, fileObj);
            result.push_back(std::move(docFile));
            env_->DeleteLocalRef(fileObj);
        }
    }

    env_->DeleteLocalRef(filesArray);
    return result;
}


int64_t DocumentFile::length(){
    JNIEnv *env_ = get_env(jvm_);
    jclass documentFileClass = env_->GetObjectClass(documentFileObj_);
    jmethodID lengthMethod = env_->GetMethodID(documentFileClass, "length", "()J");
    return env_->CallLongMethod(documentFileObj_, lengthMethod);
}


int64_t DocumentFile::lastModified(){
    JNIEnv *env_ = get_env(jvm_);
    jclass documentFileClass = env_->GetObjectClass(documentFileObj_);
    jmethodID lastModifiedMethod = env_->GetMethodID(documentFileClass, "lastModified", "()J");
    return env_->CallLongMethod(documentFileObj_, lastModifiedMethod);
}

int DocumentFile::open_fd(const std::unique_ptr<DocumentFile>& file){
    JNIEnv *env_ = get_env(file->jvm_);
    return env_->CallStaticIntMethod(g_class_Emulator,mid_open_uri_fd,g_context,file->getUri());
}