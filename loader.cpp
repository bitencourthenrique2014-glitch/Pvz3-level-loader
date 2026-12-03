// PvZ3 level loader (NAO TESTADO). Alvo: libil2cpp.so arm64, build 36.0.9, Unity 6000.3.12f1.
// Intercepta BattleDefinitionProvider.GetBattle(int battleId). Le o level de DENTRO do APK:
// assets/Levels/<battleId>.json, ou assets/Levels/default.json (vale para qualquer fase).
#include <android/log.h>
#include <android/asset_manager.h>
#include <android/asset_manager_jni.h>
#include <jni.h>
#include <cstdarg>
#include <set>
#include <dlfcn.h>
#include <pthread.h>
#include <sys/stat.h>
#include <unistd.h>
#include <cstdint>
#include <cstdio>
#include <cstring>
#include <fstream>
#include <map>
#include <mutex>
#include <sstream>
#include <string>
#include <sys/mman.h>
#include <cstddef>

#define TAG "PvZLoader"
// RVA de BattleDefinitionProvider.GetBattle(int) tirado do dump (0x029EACD8-0x029EAD54).
// Vale SO para o APK 36.0.9. Em outra versao do jogo, refaca o dump e troque aqui.
static constexpr uintptr_t RVA_GET_BATTLE = 0x029EACD8;

static std::string g_dir;      // pasta dos levels
static std::mutex g_mu;

static void logf(const char* fmt, ...) {
    char buf[1024];
    va_list ap; va_start(ap, fmt); vsnprintf(buf, sizeof buf, fmt, ap); va_end(ap);
    __android_log_print(ANDROID_LOG_INFO, TAG, "%s", buf);
    if (!g_dir.empty()) {
        std::lock_guard<std::mutex> l(g_mu);
        FILE* f = fopen((g_dir + "/loader.log").c_str(), "a");
        if (f) { fprintf(f, "%s\n", buf); fclose(f); }
    }
}

// ---- API do il2cpp (resolvida por dlsym; libil2cpp.so exporta estas funcoes) ----
typedef void* (*fn_domain_get)();
typedef void** (*fn_domain_get_assemblies)(void*, size_t*);
typedef void* (*fn_assembly_get_image)(void*);
typedef void* (*fn_class_from_name)(void*, const char*, const char*);
typedef void* (*fn_object_get_class)(void*);
typedef void* (*fn_get_method)(void*, const char*, int);
typedef void* (*fn_runtime_invoke)(void*, void*, void**, void**);
typedef void* (*fn_string_new)(const char*);
typedef uint16_t* (*fn_string_chars)(void*);
typedef int32_t (*fn_string_length)(void*);
typedef uint32_t (*fn_gchandle_new)(void*, int);
typedef void* (*fn_gchandle_get_target)(uint32_t);

static fn_domain_get il_domain_get;
static fn_domain_get_assemblies il_domain_get_assemblies;
static fn_assembly_get_image il_assembly_get_image;
static fn_class_from_name il_class_from_name;
static fn_object_get_class il_object_get_class;
static fn_get_method il_get_method;
static fn_runtime_invoke il_runtime_invoke;
static fn_string_new il_string_new;
static fn_string_chars il_string_chars;
static fn_string_length il_string_length;
static fn_gchandle_new il_gchandle_new;            // pode ser null
static fn_gchandle_get_target il_gchandle_target;  // pode ser null

static std::string toStd(void* s) {
    if (!s) return "";
    uint16_t* c = il_string_chars(s); int n = il_string_length(s);
    std::string o; for (int i = 0; i < n && i < 600; i++) o += (c[i] < 128 ? (char)c[i] : '?');
    return o;
}
static std::string excMessage(void* exc) {
    if (!exc) return "";
    void* m = il_get_method(il_object_get_class(exc), "get_Message", 0);
    if (!m) return "(sem get_Message)";
    void* e2 = nullptr;
    void* s = il_runtime_invoke(m, exc, nullptr, &e2);
    return toStd(s);
}
static void* findClass(const char* ns, const char* name) {
    size_t n = 0; void** asms = il_domain_get_assemblies(il_domain_get(), &n);
    for (size_t i = 0; i < n; i++) {
        void* img = il_assembly_get_image(asms[i]);
        void* k = img ? il_class_from_name(img, ns, name) : nullptr;
        if (k) return k;
    }
    return nullptr;
}

// Le BattleElementaryDefinition.Parser e chama Parser.ParseJson(string).
static void* parseBattleJson(const std::string& json) {
    static void* klass = nullptr;
    if (!klass) klass = findClass("Yeti.Data", "BattleElementaryDefinition");
    if (!klass) { logf("ERRO: classe BattleElementaryDefinition nao encontrada"); return nullptr; }
    void* getParser = il_get_method(klass, "get_Parser", 0);
    if (!getParser) { logf("ERRO: get_Parser nao encontrado"); return nullptr; }
    void* exc = nullptr;
    void* parser = il_runtime_invoke(getParser, nullptr, nullptr, &exc);
    if (!parser) { logf("ERRO: Parser nulo %s", excMessage(exc).c_str()); return nullptr; }
    void* parse = il_get_method(il_object_get_class(parser), "ParseJson", 1);
    if (!parse) { logf("ERRO: ParseJson nao encontrado"); return nullptr; }
    void* args[1] = { il_string_new(json.c_str()) };
    exc = nullptr;
    void* res = il_runtime_invoke(parse, parser, args, &exc);
    if (exc) { logf("ERRO ao ler JSON: %s", excMessage(exc).c_str()); return nullptr; }
    return res;
}

// ---- leitura de arquivos de dentro do APK (assets/) ----
static JavaVM* g_vm = nullptr;
static AAssetManager* g_am = nullptr;

// Este arquivo vira o "libmain.so" do APK. O libmain.so ORIGINAL do jogo e renomeado para
// libmain_orig.so; aqui guardamos a JavaVM e repassamos a chamada para o original.
extern "C" JNIEXPORT jint JNICALL JNI_OnLoad(JavaVM* vm, void* reserved) {
    g_vm = vm;
    void* h = dlopen("libmain_orig.so", RTLD_NOW);
    if (!h) { logf("ERRO: libmain_orig.so nao encontrado (renomeie o libmain.so original)"); return JNI_VERSION_1_6; }
    typedef jint (*OnLoadFn)(JavaVM*, void*);
    OnLoadFn f = (OnLoadFn)dlsym(h, "JNI_OnLoad");
    return f ? f(vm, reserved) : JNI_VERSION_1_6;
}

static bool initAssets() {
    for (int i = 0; i < 400 && !g_vm; i++) usleep(100000);
    if (!g_vm) { logf("ERRO: JavaVM indisponivel"); return false; }
    JNIEnv* env = nullptr;
    if (g_vm->GetEnv((void**)&env, JNI_VERSION_1_6) != JNI_OK) g_vm->AttachCurrentThread(&env, nullptr);
    jclass at = env->FindClass("android/app/ActivityThread");
    jmethodID cur = env->GetStaticMethodID(at, "currentApplication", "()Landroid/app/Application;");
    jobject app = nullptr;
    for (int i = 0; i < 100 && !app; i++) { app = env->CallStaticObjectMethod(at, cur); if (!app) usleep(100000); }
    if (!app) { logf("ERRO: Application indisponivel"); return false; }
    jclass ctx = env->FindClass("android/content/Context");
    jobject am = env->CallObjectMethod(app, env->GetMethodID(ctx, "getAssets", "()Landroid/content/res/AssetManager;"));
    g_am = AAssetManager_fromJava(env, env->NewGlobalRef(am));
    return g_am != nullptr;
}

static bool readAsset(const std::string& name, std::string& out) {
    if (!g_am) return false;
    AAsset* a = AAssetManager_open(g_am, name.c_str(), AASSET_MODE_BUFFER);
    if (!a) return false;
    const void* buf = AAsset_getBuffer(a);
    if (buf) out.assign((const char*)buf, (size_t)AAsset_getLength(a));
    AAsset_close(a);
    return buf != nullptr;
}

static std::map<int, uint32_t> g_cache;   // battleId -> gchandle (0 = nao ha override / falhou)
static int g_lastLogged = -1;

static void* (*orig_GetBattle)(void*, int32_t, const void*) = nullptr;

static void* hook_GetBattle(void* self, int32_t id, const void* mi) {
    void* orig = orig_GetBattle(self, id, mi);
    if (id != g_lastLogged) { g_lastLogged = id; logf("GetBattle(%d) -> original %s", id, orig ? "existe" : "nulo"); }

    auto it = g_cache.find(id);
    if (it != g_cache.end()) {
        if (it->second == 0 || !il_gchandle_target) return orig;
        void* o = il_gchandle_target(it->second);
        return o ? o : orig;
    }
    std::string json, used = "Levels/" + std::to_string(id) + ".json";
    if (!readAsset(used, json)) { used = "Levels/default.json"; if (!readAsset(used, json)) { g_cache[id] = 0; return orig; } }
    void* obj = parseBattleJson(json);
    if (!obj || !il_gchandle_new) { logf("Falhou ao usar %s, level original mantido", used.c_str()); g_cache[id] = 0; return obj ? obj : orig; }
    g_cache[id] = il_gchandle_new(obj, 0);
    logf("Level %d agora usa assets/%s", id, used.c_str());
    return obj;
}

// ---- hook inline proprio para arm64 (sem biblioteca externa) ----
// Troca as 4 primeiras instrucoes da funcao por: LDR X16,#8 ; BR X16 ; .quad destino
// e monta um trampolim que executa as instrucoes originais e volta para target+16.
// So trata ADRP (que e relocado); se achar outra instrucao dependente de posicao, recusa.
static bool hookFunction(void* target, void* replacement, void** origOut) {
    uint32_t* t = (uint32_t*)target;
    uint8_t* tr = (uint8_t*)mmap(nullptr, 4096, PROT_READ | PROT_WRITE, MAP_PRIVATE | MAP_ANONYMOUS, -1, 0);
    if (tr == MAP_FAILED) { logf("ERRO: mmap do trampolim falhou"); return false; }
    uint32_t* o = (uint32_t*)tr;
    for (int i = 0; i < 4; i++) {
        uint32_t w = t[i];
        if ((w & 0x9F000000) == 0x90000000) {                       // ADRP Xd, page
            uint32_t rd = w & 0x1F;
            int64_t imm = (int64_t)((((w >> 5) & 0x7FFFF) << 2) | ((w >> 29) & 3));
            if (imm & (1 << 20)) imm -= (1 << 21);                  // sinal (21 bits)
            uint64_t pc = (uint64_t)(uintptr_t)(t + i);
            uint64_t page = (pc & ~0xFFFULL) + ((uint64_t)imm << 12);
            *o++ = 0x58000040 | rd;                                 // LDR Xd, #8
            *o++ = 0x14000003;                                      // B +12 (pula o literal)
            memcpy(o, &page, 8); o += 2;
        } else if ((w & 0x9F000000) == 0x10000000 || (w & 0x3B000000) == 0x18000000 ||
                   (w & 0x7C000000) == 0x14000000 || (w & 0xFF000010) == 0x54000000 ||
                   (w & 0x7E000000) == 0x34000000 || (w & 0x7E000000) == 0x36000000) {
            logf("ERRO: instrucao %08x no inicio da funcao nao pode ser copiada", w);
            munmap(tr, 4096); return false;
        } else *o++ = w;
    }
    uint64_t back = (uint64_t)(uintptr_t)(t + 4);
    *o++ = 0x58000050;                                              // LDR X16, #8
    *o++ = 0xD61F0200;                                              // BR X16
    memcpy(o, &back, 8); o += 2;
    __builtin___clear_cache((char*)tr, (char*)o);
    mprotect(tr, 4096, PROT_READ | PROT_EXEC);

    uintptr_t pg = (uintptr_t)target & ~0xFFFUL;
    if (mprotect((void*)pg, 8192, PROT_READ | PROT_WRITE | PROT_EXEC) != 0) { logf("ERRO: mprotect do alvo falhou"); return false; }
    uint32_t patch[4] = { 0x58000050, 0xD61F0200, 0, 0 };
    uint64_t dst = (uint64_t)(uintptr_t)replacement; memcpy(&patch[2], &dst, 8);
    *origOut = (void*)tr;
    memcpy(target, patch, 16);
    __builtin___clear_cache((char*)target, (char*)target + 16);
    mprotect((void*)pg, 8192, PROT_READ | PROT_EXEC);
    return true;
}

static uintptr_t moduleBase(const char* lib) {
    std::ifstream f("/proc/self/maps"); std::string line;
    while (std::getline(f, line)) {
        if (line.find(lib) == std::string::npos) continue;
        unsigned long start = 0, end = 0, off = 0; char perms[8], dev[16]; unsigned long inode;
        if (sscanf(line.c_str(), "%lx-%lx %7s %lx %15s %lu", &start, &end, perms, &off, dev, &inode) >= 4 && off == 0) return start;
    }
    return 0;
}

static std::string packageName() {
    std::ifstream f("/proc/self/cmdline"); std::string s; std::getline(f, s, '\0'); return s;
}

static void* installThread(void*) {
    std::string pkg = packageName();
    std::string dir = "/storage/emulated/0/Android/data/" + pkg + "/files/Levels";
    mkdir(("/storage/emulated/0/Android/data/" + pkg + "/files").c_str(), 0777);
    mkdir(dir.c_str(), 0777);
    g_dir = dir;
    logf("Loader iniciado. Log em: %s", dir.c_str());
    logf("Assets do APK: %s", initAssets() ? "OK" : "FALHOU");

    void* h = nullptr;
    for (int i = 0; i < 1200 && !h; i++) { h = dlopen("libil2cpp.so", RTLD_NOLOAD); if (!h) usleep(250000); }
    if (!h) { logf("ERRO: libil2cpp.so nao carregou"); return nullptr; }

    #define SYM(var, name) var = (decltype(var))dlsym(h, name)
    SYM(il_domain_get, "il2cpp_domain_get"); SYM(il_domain_get_assemblies, "il2cpp_domain_get_assemblies");
    SYM(il_assembly_get_image, "il2cpp_assembly_get_image"); SYM(il_class_from_name, "il2cpp_class_from_name");
    SYM(il_object_get_class, "il2cpp_object_get_class"); SYM(il_get_method, "il2cpp_class_get_method_from_name");
    SYM(il_runtime_invoke, "il2cpp_runtime_invoke"); SYM(il_string_new, "il2cpp_string_new");
    SYM(il_string_chars, "il2cpp_string_chars"); SYM(il_string_length, "il2cpp_string_length");
    SYM(il_gchandle_new, "il2cpp_gchandle_new"); SYM(il_gchandle_target, "il2cpp_gchandle_get_target");
    if (!il_domain_get || !il_domain_get_assemblies || !il_assembly_get_image || !il_class_from_name ||
        !il_object_get_class || !il_get_method || !il_runtime_invoke || !il_string_new ||
        !il_string_chars || !il_string_length) { logf("ERRO: faltam funcoes exportadas do il2cpp"); return nullptr; }

    for (int i = 0; i < 1200 && !il_domain_get(); i++) usleep(250000);   // espera o runtime iniciar
    uintptr_t base = moduleBase("libil2cpp.so");
    if (!base) { logf("ERRO: base do libil2cpp.so nao encontrada"); return nullptr; }
    void* target = (void*)(base + RVA_GET_BATTLE);
    bool okHook = hookFunction(target, (void*)hook_GetBattle, (void**)&orig_GetBattle);
    logf("Hook em %p (base %p + 0x%lx): %s", target, (void*)base, (unsigned long)RVA_GET_BATTLE, okHook ? "OK" : "FALHOU");
    return nullptr;
}

__attribute__((constructor)) static void entry() {
    pthread_t t; pthread_create(&t, nullptr, installThread, nullptr); pthread_detach(t);
}
