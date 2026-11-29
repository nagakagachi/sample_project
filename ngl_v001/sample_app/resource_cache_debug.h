#pragma once

#include <algorithm>
#include <array>
#include <cstddef>
#include <cstdio>

#include "imgui/imgui_interface.h"
#include "resource/resource_manager.h"

namespace ngl::sample
{
    class ResourceCacheHistory
    {
    public:
        void Record(double now, const res::ResourceManager::CacheStats& stats,
            res::ResourceManager::CacheBytes budget)
        {
            if (count_ && now < next_sample_)
                return;
            next_sample_ = now + k_interval_seconds;
            samples_[next_] = {now, stats.in_use, stats.idle, budget};
            next_ = (next_ + 1) % samples_.size();
            count_ = std::min(count_ + 1, samples_.size());
        }

        void Draw(double now) const
        {
            ImGui::TextUnformatted("Last 30 s");
            ImGui::TextColored(ImVec4(0.32f, 0.84f, 0.90f, 1.0f), "Cached for reuse (unreferenced)");
            ImGui::SameLine();
            ImGui::TextUnformatted("| In use | Idle budget (amber)");
            DrawPlot("CPU (MiB)", now, &res::ResourceManager::CacheBytes::cpu);
            DrawPlot("GPU (MiB)", now, &res::ResourceManager::CacheBytes::gpu);
        }

    private:
        using Bytes = res::ResourceManager::CacheBytes;
        static constexpr double k_duration_seconds = 30.0;
        static constexpr double k_interval_seconds = 0.2;
        struct Sample
        {
            double time = 0.0;
            Bytes in_use;
            Bytes idle;
            Bytes budget;
        };

        void DrawPlot(const char* label, double now, u64 Bytes::*metric) const
        {
            ImGui::TextUnformatted(label);
            const ImVec2 min = ImGui::GetCursorScreenPos();
            const ImVec2 size(std::max(80.0f, ImGui::GetContentRegionAvail().x), 84.0f);
            const ImVec2 max(min.x + size.x, min.y + size.y);
            ImGui::Dummy(size);
            auto* draw = ImGui::GetWindowDrawList();
            draw->AddRectFilled(min, max, IM_COL32(19, 24, 32, 255));

            if (!count_)
                return;

            const double oldest = now - k_duration_seconds;
            const std::size_t first = (next_ + samples_.size() - count_) % samples_.size();
            u64 peak = 1024 * 1024;
            for (std::size_t i = 0; i < count_; ++i)
            {
                const auto& sample = samples_[(first + i) % samples_.size()];
                if (sample.time >= oldest)
                    peak = std::max({peak, sample.in_use.*metric, sample.idle.*metric, sample.budget.*metric});
            }
            const auto plot = [&](double time, u64 bytes)
            {
                const float x = static_cast<float>(std::clamp((time - oldest) / k_duration_seconds, 0.0, 1.0));
                const float y = static_cast<float>(static_cast<double>(bytes) / peak);
                return ImVec2(min.x + x * size.x, max.y - 6.0f - y * (size.y - 12.0f));
            };
            char scale[32];
            std::snprintf(scale, sizeof(scale), "%.0f", peak / (1024.0 * 1024.0));
            draw->AddText(ImVec2(min.x + 4.0f, min.y + 2.0f), IM_COL32(145, 153, 168, 255), scale);

            constexpr ImU32 idle_color = IM_COL32(81, 215, 230, 255);
            constexpr ImU32 in_use_color = IM_COL32(164, 174, 190, 230);
            constexpr ImU32 budget_color = IM_COL32(235, 176, 58, 255);
            const Sample* previous = nullptr;
            for (std::size_t i = 0; i < count_; ++i)
            {
                const auto& sample = samples_[(first + i) % samples_.size()];
                if (sample.time < oldest)
                    continue;
                if (previous)
                {
                    draw->AddLine(plot(previous->time, previous->in_use.*metric), plot(sample.time, sample.in_use.*metric), in_use_color);
                    draw->AddLine(plot(previous->time, previous->idle.*metric), plot(sample.time, sample.idle.*metric), idle_color, 2.0f);
                    const auto corner = plot(sample.time, previous->budget.*metric);
                    draw->AddLine(plot(previous->time, previous->budget.*metric), corner, budget_color);
                    draw->AddLine(corner, plot(sample.time, sample.budget.*metric), budget_color);
                }
                previous = &sample;
            }
            if (previous)
            {
                draw->AddLine(plot(previous->time, previous->in_use.*metric), plot(now, previous->in_use.*metric), in_use_color);
                draw->AddLine(plot(previous->time, previous->idle.*metric), plot(now, previous->idle.*metric), idle_color, 2.0f);
                draw->AddLine(plot(previous->time, previous->budget.*metric), plot(now, previous->budget.*metric), budget_color);
            }
        }

        // 経過秒を保存し、フレームレートに関係なく横軸を実時間にする。
        std::array<Sample, 152> samples_{};
        std::size_t next_ = 0;
        std::size_t count_ = 0;
        double next_sample_ = 0.0;
    };
}

