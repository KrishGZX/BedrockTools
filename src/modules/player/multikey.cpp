#include "multikey.hpp"
#include "modules/ModuleRegistry.hpp"
#include <pl/Input.hpp>
#include <pl/Logger.hpp>
#include <algorithm>
#include <initializer_list>

namespace {

JavaVM* g_vm = nullptr;

// Hamara apna inject kiya hua click launcher se ghoom ke wapas onMouseEvent me aata hai.
// Ye flag usko pehchanta hai (injection usi thread par synchronous hota hai).
thread_local bool t_injecting = false;

constexpr jint kActionDown = 0;
constexpr jint kActionUp = 1;
constexpr jint kButtonPress = 11;
constexpr jint kButtonRelease = 12;
constexpr jint kSourceMouse = 0x00002002;
constexpr jint kToolTypeMouse = 3;

// Mod menu me ye naam "keybind" wale integer entries ki tarah key-picker ban jate hain
constexpr const char* kAttackKeyNames[3] = {"attackDestroyKeybind1", "attackDestroyKeybind2", "attackDestroyKeybind3"};
constexpr const char* kUseKeyNames[3] = {"usePlaceKeybind1", "usePlaceKeybind2", "usePlaceKeybind3"};

struct JniCache {
    bool ready = false;
    jclass manager{}, activityCls{}, windowCls{}, viewCls{}, clock{}, motion{}, props{}, coords{};
    jmethodID managerGet{}, activityTouch{}, activityGeneric{}, getWindow{}, getDecor{};
    jmethodID viewWidth{}, viewHeight{}, uptime{}, obtain{}, recycle{}, setActionButton{};
    jmethodID propsCtor{}, coordsCtor{};
    jfieldID activityField{}, propId{}, propTool{}, coordX{}, coordY{}, coordPressure{}, coordSize{};
} J;

pl::log::Logger& logger() {
    return pl::log::Logger::getOrCreate("BedrockTools");
}

} // namespace

void setMultiKeyJavaVm(JavaVM* vm) {
    g_vm = vm;
    if (!vm || J.ready) return;

    JNIEnv* env = nullptr;
    bool attached = false;
    const auto status = vm->GetEnv(reinterpret_cast<void**>(&env), JNI_VERSION_1_6);
    if (status == JNI_EDETACHED) {
        if (vm->AttachCurrentThread(&env, nullptr) != JNI_OK) return;
        attached = true;
    } else if (status != JNI_OK) {
        return;
    }
    if (!env) return;

    auto cls = [&](const char* name) -> jclass {
        jclass local = env->FindClass(name);
        if (!local) {
            env->ExceptionClear();
            return nullptr;
        }
        auto global = static_cast<jclass>(env->NewGlobalRef(local));
        env->DeleteLocalRef(local);
        return global;
    };

    J.manager = cls("org/levimc/launcher/core/mods/inbuilt/overlay/InbuiltOverlayManager");
    J.activityCls = cls("android/app/Activity");
    J.windowCls = cls("android/view/Window");
    J.viewCls = cls("android/view/View");
    J.clock = cls("android/os/SystemClock");
    J.motion = cls("android/view/MotionEvent");
    J.props = cls("android/view/MotionEvent$PointerProperties");
    J.coords = cls("android/view/MotionEvent$PointerCoords");

    bool ok = J.manager && J.activityCls && J.windowCls && J.viewCls && J.clock && J.motion && J.props && J.coords;
    if (ok) {
        J.managerGet = env->GetStaticMethodID(J.manager, "getInstance",
            "()Lorg/levimc/launcher/core/mods/inbuilt/overlay/InbuiltOverlayManager;");
        J.activityField = env->GetFieldID(J.manager, "activity", "Landroid/app/Activity;");
        J.activityTouch = env->GetMethodID(J.activityCls, "dispatchTouchEvent", "(Landroid/view/MotionEvent;)Z");
        J.activityGeneric = env->GetMethodID(J.activityCls, "dispatchGenericMotionEvent", "(Landroid/view/MotionEvent;)Z");
        J.getWindow = env->GetMethodID(J.activityCls, "getWindow", "()Landroid/view/Window;");
        J.getDecor = env->GetMethodID(J.windowCls, "getDecorView", "()Landroid/view/View;");
        J.viewWidth = env->GetMethodID(J.viewCls, "getWidth", "()I");
        J.viewHeight = env->GetMethodID(J.viewCls, "getHeight", "()I");
        J.uptime = env->GetStaticMethodID(J.clock, "uptimeMillis", "()J");
        J.obtain = env->GetStaticMethodID(J.motion, "obtain",
            "(JJII[Landroid/view/MotionEvent$PointerProperties;[Landroid/view/MotionEvent$PointerCoords;IIFFIIII)Landroid/view/MotionEvent;");
        J.recycle = env->GetMethodID(J.motion, "recycle", "()V");
        J.propsCtor = env->GetMethodID(J.props, "<init>", "()V");
        J.coordsCtor = env->GetMethodID(J.coords, "<init>", "()V");
        J.propId = env->GetFieldID(J.props, "id", "I");
        J.propTool = env->GetFieldID(J.props, "toolType", "I");
        J.coordX = env->GetFieldID(J.coords, "x", "F");
        J.coordY = env->GetFieldID(J.coords, "y", "F");
        J.coordPressure = env->GetFieldID(J.coords, "pressure", "F");
        J.coordSize = env->GetFieldID(J.coords, "size", "F");
        // optional (API 23+)
        J.setActionButton = env->GetMethodID(J.motion, "setActionButton", "(I)V");
        if (env->ExceptionCheck()) env->ExceptionClear();

        ok = J.managerGet && J.activityField && J.activityTouch && J.activityGeneric && J.getWindow &&
             J.getDecor && J.viewWidth && J.viewHeight && J.uptime && J.obtain && J.recycle &&
             J.propsCtor && J.coordsCtor && J.propId && J.propTool && J.coordX && J.coordY &&
             J.coordPressure && J.coordSize;
    }
    if (env->ExceptionCheck()) env->ExceptionClear();

    J.ready = ok;
    if (!ok) logger().error("MultiKey: Java classes/methods not found, click injection disabled");
    if (attached) vm->DetachCurrentThread();
}

MultiKeyModule::MultiKeyModule()
    : Module("MultiKey", "Extra keys for attack/destroy and use/place.") {
    m_attack.button = 1;
    m_use.button = 2;
    // Keys default me khali (0). Mod menu se set hoti hain.
}

void MultiKeyModule::onInit() {
    pl::input::registerKeyCallback([this](const pl::input::KeyEvent& event) {
        return onKey(event.keyCode, event.isKeyDown);
    });
}

void MultiKeyModule::onDisable() {
    releaseAll();
}

bool MultiKeyModule::onMouseEvent(int button, bool isDown) {
    // Hamara apna inject kiya hua event: ignore (aur lock mat lo, onKey lock pakde hue hai)
    if (t_injecting) return false;
    std::lock_guard<std::mutex> lock(m_mutex);
    if (button == 1) m_attack.physicalDown = isDown;
    else if (button == 2) m_use.physicalDown = isDown;
    return false;
}

bool MultiKeyModule::onKey(int keyCode, bool isDown) {
    if (keyCode <= 0) return false;
    std::lock_guard<std::mutex> lock(m_mutex);

    Action* action = nullptr;
    for (Action* candidate : {&m_attack, &m_use}) {
        if (std::find(candidate->keys.begin(), candidate->keys.end(), keyCode) != candidate->keys.end()) {
            action = candidate;
            break;
        }
    }
    if (!action) return false;

    if (!isDown) {
        // Release hamesha process karo (module band ho gaya ho tab bhi), warna click atak jayega
        if (action->held.erase(keyCode) == 0) return false;
        if (action->held.empty() && action->injectedDown) {
            action->injectedDown = false;
            inject(action->button, false);
        }
        return true;
    }

    if (action->held.count(keyCode)) return true; // key auto-repeat, ignore

    // Module band ho ya chat/inventory khula ho to key ko normal chalne do
    if (!enabled || ModuleRegistry::get().keybindBlocked()) return false;

    action->held.insert(keyCode);
    if (!action->physicalDown) {
        // Har nayi key press = naya click
        if (action->injectedDown) {
            inject(action->button, false);
            action->injectedDown = false;
        }
        action->injectedDown = inject(action->button, true);
    }
    return true;
}

void MultiKeyModule::releaseAll() {
    std::lock_guard<std::mutex> lock(m_mutex);
    for (Action* action : {&m_attack, &m_use}) {
        action->held.clear();
        if (action->injectedDown) {
            action->injectedDown = false;
            inject(action->button, false);
        }
    }
}

bool MultiKeyModule::inject(int button, bool down) {
    if (!J.ready || !g_vm) return false;

    JNIEnv* env = nullptr;
    if (g_vm->GetEnv(reinterpret_cast<void**>(&env), JNI_VERSION_1_6) != JNI_OK || !env) return false;
    if (env->PushLocalFrame(32) != JNI_OK) {
        env->ExceptionClear();
        return false;
    }

    auto failed = [&]() {
        if (env->ExceptionCheck()) {
            env->ExceptionClear();
            return true;
        }
        return false;
    };

    bool ok = false;
    do {
        jobject manager = env->CallStaticObjectMethod(J.manager, J.managerGet);
        if (failed() || !manager) break;
        jobject activity = env->GetObjectField(manager, J.activityField);
        if (failed() || !activity) break;
        jobject window = env->CallObjectMethod(activity, J.getWindow);
        if (failed() || !window) break;
        jobject decor = env->CallObjectMethod(window, J.getDecor);
        if (failed() || !decor) break;

        const float x = env->CallIntMethod(decor, J.viewWidth) / 2.0f;
        const float y = env->CallIntMethod(decor, J.viewHeight) / 2.0f;
        if (failed()) break;

        jobjectArray propsArray = env->NewObjectArray(1, J.props, nullptr);
        jobjectArray coordsArray = env->NewObjectArray(1, J.coords, nullptr);
        jobject prop = env->NewObject(J.props, J.propsCtor);
        jobject coord = env->NewObject(J.coords, J.coordsCtor);
        if (failed() || !propsArray || !coordsArray || !prop || !coord) break;
        env->SetIntField(prop, J.propId, 0);
        env->SetIntField(prop, J.propTool, kToolTypeMouse);
        env->SetFloatField(coord, J.coordX, x);
        env->SetFloatField(coord, J.coordY, y);
        env->SetFloatField(coord, J.coordPressure, down ? 1.0f : 0.0f);
        env->SetFloatField(coord, J.coordSize, 1.0f);
        env->SetObjectArrayElement(propsArray, 0, prop);
        env->SetObjectArrayElement(coordsArray, 0, coord);

        const jlong now = env->CallStaticLongMethod(J.clock, J.uptime);
        if (down) m_downTime = now;

        // Ek MotionEvent banao aur Activity ko bhejo (launcher ka PreloaderInput hook wahin se guzrega)
        auto send = [&](jint action, jint buttonState, jint actionButton, bool generic) -> bool {
            jobject event = env->CallStaticObjectMethod(J.motion, J.obtain,
                static_cast<jlong>(m_downTime), now, action, 1, propsArray, coordsArray,
                0, buttonState, 1.0f, 1.0f, 0, 0, kSourceMouse, 0);
            if (failed() || !event) return false;
            if (J.setActionButton && actionButton != 0) {
                env->CallVoidMethod(event, J.setActionButton, actionButton);
                if (failed()) return false;
            }
            t_injecting = true;
            env->CallBooleanMethod(activity, generic ? J.activityGeneric : J.activityTouch, event);
            t_injecting = false;
            const bool dispatchFailed = failed();
            env->CallVoidMethod(event, J.recycle);
            failed();
            return !dispatchFailed;
        };

        // Asli mouse jaisa sequence: DOWN -> BUTTON_PRESS ... BUTTON_RELEASE -> UP
        if (down) {
            ok = send(kActionDown, button, 0, false) && send(kButtonPress, button, button, true);
        } else {
            ok = send(kButtonRelease, 0, button, true) && send(kActionUp, 0, 0, false);
        }
    } while (false);

    t_injecting = false;
    env->PopLocalFrame(nullptr);
    if (!ok) logger().error("MultiKey: click injection failed");
    return ok;
}

void MultiKeyModule::loadConfig(const nlohmann::json& j) {
    {
        std::lock_guard<std::mutex> lock(m_mutex);
        auto readKeys = [&](const char* const (&names)[3], std::array<int, 3>& out) {
            for (int i = 0; i < 3; ++i) {
                if (j.contains(names[i]) && j[names[i]].is_number_integer()) {
                    out[i] = std::max(0, j[names[i]].get<int>());
                }
            }
        };
        readKeys(kAttackKeyNames, m_attack.keys);
        readKeys(kUseKeyNames, m_use.keys);
    }
    Module::loadConfig(j);
}

void MultiKeyModule::saveConfig(nlohmann::json& j) {
    Module::saveConfig(j);
    std::lock_guard<std::mutex> lock(m_mutex);
    for (int i = 0; i < 3; ++i) {
        j[kAttackKeyNames[i]] = m_attack.keys[i];
        j[kUseKeyNames[i]] = m_use.keys[i];
    }
}
