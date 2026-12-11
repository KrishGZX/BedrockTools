#pragma once

#include "../Module.hpp"
#include <jni.h>
#include <array>
#include <mutex>
#include <set>
#include <vector>

// Runtime::load se ek baar call hota hai: JavaVM save karta hai aur
// Java classes/methods cache karta hai (OverlayBridge jaisa pattern).
void setMultiKeyJavaVm(JavaVM* vm);

class MultiKeyModule : public Module {
public:
    MultiKeyModule();

    void onInit() override;
    void onDisable() override;
    bool onMouseEvent(int button, bool isDown) override;
    void loadConfig(const nlohmann::json& j) override;
    void saveConfig(nlohmann::json& j) override;

private:
    struct Action {
        int button = 0;               // 1 = left (attack/destroy), 2 = right (use/place)
        std::array<int, 3> keys{};    // Android keyCodes (3 slots), 0 = unset
        std::set<int> held;           // abhi dabi hui extra keys
        bool physicalDown = false;    // asli mouse button dabaa hai
        bool injectedDown = false;    // hamne click inject karke dabaa rakha hai
    };

    bool onKey(int keyCode, bool isDown);
    bool inject(int button, bool down);
    void releaseAll();

    Action m_attack;
    Action m_use;
    std::mutex m_mutex;
    long long m_downTime = 0;
};
