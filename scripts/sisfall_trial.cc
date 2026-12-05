#include "fall_detector.h"
#include <algorithm>
#include <cstdio>
#include <iostream>
#include <string>

// [Co] 输入直接取自 SisFall 文本；每个 @ 行开始独立试次，与板端共用检测器。
int main() {
    std::string line, name;
    FallDetector detector;
    float sum[6]{};
    int rows = 0, alerts = 0, candidate_ms = 0, first_delay_ms = -1;
    auto finish = [&] {
        if (!name.empty()) std::cout << name << ',' << rows << ',' << alerts << ',' << first_delay_ms << '\n';
    };
    while (std::getline(std::cin, line)) {
        if (line.empty() || line == "\r") continue;
        if (line.front() == '@') {
            finish();
            name = line.substr(1);
            detector = FallDetector{};
            rows = alerts = candidate_ms = 0;
            first_delay_ms = -1;
            std::fill_n(sum, 6, 0.f);
            continue;
        }
        int raw[6];
        if (std::sscanf(line.c_str(), "%d,%d,%d,%d,%d,%d", &raw[0], &raw[1], &raw[2],
                        &raw[3], &raw[4], &raw[5]) != 6) return 2;
        for (int i = 0; i < 6; ++i) sum[i] += raw[i];
        if (++rows % 4) continue;
        float v[6];
        for (int i = 0; i < 6; ++i) {
            float limit = i < 3 ? 8.f : 1000.f;
            float scale = i < 3 ? 256.f : 16.384f;
            v[i] = std::clamp(sum[i]/(4*scale), -limit, limit);
            sum[i] = 0;
        }
        int ms = (rows-1)*5;
        auto before = detector.state();
        detector.Update(ms*1000LL, {v[0],v[1],v[2]}, {v[3],v[4],v[5]});
        if (before != FallState::Candidate && detector.state() == FallState::Candidate) candidate_ms = ms;
        if (detector.state() == FallState::Pending) {
            if (++alerts == 1) first_delay_ms = ms - candidate_ms;
            detector.Reset(ms*1000LL, "simulated button acknowledgement");
        }
    }
    finish();
}
