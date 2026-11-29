#pragma once

#include <algorithm>
#include <array>
#include <cmath>
#include <filesystem>
#include <limits>
#include <string>
#include <optional>

#include "imgui/imgui_interface.h"
#include "math/math.h"
#include "platform/win/window.win.h"
#include "resource/resource_manager.h"

#include <commdlg.h>
#pragma comment(lib, "Comdlg32.lib")

namespace ngl::sample
{
    inline std::filesystem::path PickModelFile(HWND owner, std::string& status)
    {
        std::array<wchar_t, 32768> filename{};
        OPENFILENAMEW dialog{};
        dialog.lStructSize = sizeof(dialog);
        dialog.hwndOwner = owner;
        dialog.lpstrFilter = L"3D models (*.gltf;*.glb;*.fbx;*.obj)\0*.gltf;*.glb;*.fbx;*.obj\0";
        dialog.lpstrFile = filename.data();
        dialog.nMaxFile = static_cast<DWORD>(filename.size());
        dialog.Flags = OFN_FILEMUSTEXIST | OFN_PATHMUSTEXIST | OFN_NOCHANGEDIR | OFN_EXPLORER;
        if (GetOpenFileNameW(&dialog))
            return std::filesystem::path(filename.data());
        if (CommDlgExtendedError())
            status = "Could not open the model file picker.";
        return {};
    }

    inline math::Mat34 PlaceModelInFront(const gfx::ResMeshData& mesh, const math::Vec3& camera,
        const math::Vec3& forward, float vertical_fov, float aspect, math::Vec3& pivot)
    {
        math::Vec3 lo(std::numeric_limits<float>::max()), hi(-std::numeric_limits<float>::max());
        bool found = false;
        for (const auto& shape : mesh.data_.shape_array_)
        {
            const auto* positions = shape.position_.GetTypedRawDataPtr();
            if (!positions)
                continue;
            for (int i = 0; i < shape.num_vertex_; ++i)
            {
                for (int axis = 0; axis < 3; ++axis)
                {
                    lo.data[axis] = std::min(lo.data[axis], positions[i].data[axis]);
                    hi.data[axis] = std::max(hi.data[axis], positions[i].data[axis]);
                }
                found = true;
            }
        }
        pivot = found ? lo + (hi - lo) * 0.5f : math::Vec3(0.0f);
        const float radius = found ? (hi - pivot).Length() : 0.0f;
        const float tan_half_fov = std::tan(vertical_fov * 0.5f) * std::min(1.0f, aspect);
        const float distance = std::max(5.0f, radius * (1.0f + 1.25f / tan_half_fov));
        auto transform = math::Mat34::Identity();
        return transform.SetColumn3(camera + forward * distance - pivot);
    }

    class ModelGizmo
    {
    public:
        enum Mode { Move, Rotate, Scale };
        int mode = Move;

        void Cancel() { active_axis_ = -1; }

        // モデルの基準点を描画と同じビューへ投影し、画面上の軸または回転リングを操作する。
        std::optional<math::Mat34> Draw(const math::Mat34& transform, const math::Vec3& local_pivot, const math::Mat34& view,
            const math::Mat44& projection, const ImGuiViewport& viewport)
        {
            const auto center = transform * local_pivot;
            const float depth = (view * center).z;
            const auto project = [&](const math::Vec3& point) -> std::optional<math::Vec2>
            {
                const auto clip = projection * math::Vec4(view * point, 1);
                if (clip.w <= 0.1f)
                    return {};
                return math::Vec2(viewport.Pos.x + (clip.x / clip.w + 1.0f) * viewport.Size.x * 0.5f,
                    viewport.Pos.y + (1.0f - clip.y / clip.w) * viewport.Size.y * 0.5f);
            };
            const auto origin = project(center);
            if (!origin || origin->x < viewport.Pos.x || origin->x > viewport.Pos.x + viewport.Size.x ||
                origin->y < viewport.Pos.y || origin->y > viewport.Pos.y + viewport.Size.y)
            {
                Cancel();
                return {};
            }

            constexpr ImU32 colors[] = {IM_COL32(245, 90, 75, 255), IM_COL32(100, 225, 85, 255), IM_COL32(85, 155, 250, 255)};
            constexpr ImU32 highlight = IM_COL32(255, 229, 135, 255);
            constexpr const char* axis_labels[] = {"X", "Y", "Z"};
            const std::array columns{transform.GetColumn0(), transform.GetColumn1(), transform.GetColumn2()};
            const std::array world_axes{math::Vec3::UnitX(), math::Vec3::UnitY(), math::Vec3::UnitZ()};
            const float world_radius = 125.0f * depth / (viewport.Size.y * projection.r1.y);

            auto* draw = ImGui::GetForegroundDrawList();
            const auto as_im = [](const math::Vec2& p) { return ImVec2(p.x, p.y); };
            const auto mouse_pos = ImGui::GetMousePos();
            const math::Vec2 mouse(mouse_pos.x, mouse_pos.y);
            if (!ImGui::IsMouseDown(ImGuiMouseButton_Left) || ImGui::IsMouseDown(ImGuiMouseButton_Right))
                Cancel();

            int hover_axis = -1;
            float best_distance = 8.0f;
            math::Vec2 hover_direction{};
            float hover_screen_length = 0.0f;
            const auto hit_segment = [&](int axis, const math::Vec2& a, const math::Vec2& b, float min_t)
            {
                const auto delta = b - a;
                const float length = delta.Length();
                if (length < 2.0f)
                    return;
                const float t = std::clamp(math::Vec2::Dot(mouse - a, delta) / (length * length), min_t, 1.0f);
                const float distance = (mouse - (a + delta * t)).Length();
                if (distance >= best_distance)
                    return;
                best_distance = distance;
                hover_axis = axis;
                hover_direction = delta / length;
                hover_screen_length = length;
            };

            draw->AddCircleFilled(as_im(*origin), 4.0f, IM_COL32_WHITE);
            for (int axis = 0; axis < 3; ++axis)
            {
                const ImU32 color = active_axis_ == axis ? highlight : colors[axis];
                if (mode == Rotate)
                {
                    constexpr int segments = 40;
                    std::optional<math::Vec2> previous;
                    for (int segment = 0; segment <= segments; ++segment)
                    {
                        const float angle = 2.0f * math::k_pi_f * segment / segments;
                        const auto p = project(center + (world_axes[(axis + 1) % 3] * std::cos(angle) +
                            world_axes[(axis + 2) % 3] * std::sin(angle)) * world_radius);
                        if (p && previous)
                        {
                            draw->AddLine(as_im(*previous), as_im(*p), color, 2.0f);
                            hit_segment(axis, *previous, *p, 0.0f);
                        }
                        previous = p;
                    }
                    continue;
                }

                const float scale = columns[axis].Length();
                const auto axis_direction = mode == Scale && scale > 0 ? columns[axis] / scale : world_axes[axis];
                const auto endpoint = project(center + axis_direction * world_radius);
                if (!endpoint || (*endpoint - *origin).Length() < 10.0f)
                    continue;
                draw->AddLine(as_im(*origin), as_im(*endpoint), color, 2.5f);
                if (mode == Move)
                    draw->AddCircleFilled(as_im(*endpoint), 5.0f, color);
                else
                    draw->AddRectFilled(as_im(*endpoint - math::Vec2(5.0f)), as_im(*endpoint + math::Vec2(5.0f)), color);
                draw->AddText(as_im(*endpoint + math::Vec2(6.0f, -7.0f)), color, axis_labels[axis]);
                hit_segment(axis, *origin, *endpoint, 0.24f);
            }

            if (hover_axis >= 0 && !ImGui::GetIO().WantCaptureMouse && !ImGui::IsWindowHovered(ImGuiHoveredFlags_AnyWindow))
            {
                ImGui::SetMouseCursor(ImGuiMouseCursor_ResizeAll);
                if (ImGui::IsMouseClicked(ImGuiMouseButton_Left) && !ImGui::IsMouseDown(ImGuiMouseButton_Right))
                {
                    active_axis_ = hover_axis;
                    start_transform_ = transform;
                    start_mouse_ = mouse;
                    drag_direction_ = hover_direction;
                    world_per_pixel_ = world_radius / hover_screen_length;
                }
            }

            if (active_axis_ < 0 || !ImGui::IsMouseDragging(ImGuiMouseButton_Left, 1.0f))
                return {};

            ImGui::SetMouseCursor(ImGuiMouseCursor_ResizeAll);
            const float travel = math::Vec2::Dot(mouse - start_mouse_, drag_direction_);
            auto result = start_transform_;
            if (mode == Move)
            {
                result.SetColumn3(result.GetColumn3() + world_axes[active_axis_] * (travel * world_per_pixel_));
            }
            else if (mode == Rotate)
            {
                const float angle = travel / 62.5f;
                const auto rotation = active_axis_ == 0 ? math::Mat33::RotAxisX(angle) :
                    active_axis_ == 1 ? math::Mat33::RotAxisY(angle) : math::Mat33::RotAxisZ(angle);
                result.SetColumn0(rotation * result.GetColumn0());
                result.SetColumn1(rotation * result.GetColumn1());
                result.SetColumn2(rotation * result.GetColumn2());
            }
            else
            {
                const std::array start_columns{result.GetColumn0(), result.GetColumn1(), result.GetColumn2()};
                const auto column = start_columns[active_axis_];
                const float scale = column.Length();
                const auto direction = scale > 0 ? column / scale : world_axes[active_axis_];
                const auto scaled = direction * std::clamp(scale * std::exp(travel * 0.015f), 0.00001f, 10000.0f);
                if (active_axis_ == 0)
                    result.SetColumn0(scaled);
                else if (active_axis_ == 1)
                    result.SetColumn1(scaled);
                else
                    result.SetColumn2(scaled);
            }
            if (mode != Move)
                result.SetColumn3(result.GetColumn3() + (start_transform_ * local_pivot - result * local_pivot));
            return result;
        }

    private:
        int active_axis_ = -1;
        math::Mat34 start_transform_ = math::Mat34::Identity();
        math::Vec2 start_mouse_{};
        math::Vec2 drag_direction_{};
        float world_per_pixel_ = 0.0f;
    };
}

