#pragma once

#include "common/cad_mesh.h"

#include <span>

namespace pulse_cad {

enum class VisibilityState : uint8_t { None, Visible, Hidden, Mixed };

inline const wchar_t* VisibilityStatus(VisibilityState state) noexcept {
    if (state == VisibilityState::Hidden) return L"已隐藏";
    if (state == VisibilityState::Mixed) return L"部分隐藏";
    return nullptr;
}

class AssemblyVisibility {
public:
    bool PartHidden(size_t index) const noexcept {
        return !hidden_parts_.empty() && hidden_parts_[index] != 0;
    }

    std::span<const uint8_t> HiddenParts() const noexcept { return hidden_parts_; }

    VisibilityState NodeState(size_t index) const noexcept {
        return node_states_.empty() ? VisibilityState::Visible : node_states_[index];
    }

    VisibilityState SelectionState(std::span<const uint8_t> selected) const noexcept {
        auto state = VisibilityState::None;
        for (size_t i = 0; i < selected.size() && state != VisibilityState::Mixed; ++i) {
            if (selected[i]) state = Merge(state, PartHidden(i));
        }
        return state;
    }

    bool AllHidden() const noexcept {
        return !hidden_parts_.empty() && std::find(hidden_parts_.begin(), hidden_parts_.end(), 0u) == hidden_parts_.end();
    }

    bool Toggle(std::span<const uint8_t> selected, std::span<const CadPart> parts,
                std::span<const CadTreeNode> nodes) {
        if (selected.size() != parts.size()) return false;
        const auto state = SelectionState(selected);
        if (state == VisibilityState::None) return false;

        SetSelectionHidden(selected, parts, nodes, state != VisibilityState::Hidden);
        return true;
    }

    bool HideSelection(std::span<const uint8_t> selected, std::span<const CadPart> parts,
                       std::span<const CadTreeNode> nodes) {
        if (selected.size() != parts.size()) return false;
        const auto state = SelectionState(selected);
        if (state != VisibilityState::Visible && state != VisibilityState::Mixed) return false;
        SetSelectionHidden(selected, parts, nodes, true);
        return true;
    }

    bool ToggleAll(std::span<const CadPart> parts, std::span<const CadTreeNode> nodes) {
        if (parts.empty()) return false;
        if (hidden_parts_.empty()) {
            hidden_parts_.assign(parts.size(), 1u);
            RefreshNodeStates(parts, nodes);
        } else {
            hidden_parts_.clear();
            node_states_.clear();
        }
        return true;
    }

private:
    void SetSelectionHidden(std::span<const uint8_t> selected, std::span<const CadPart> parts,
                            std::span<const CadTreeNode> nodes, bool hide) {
        hidden_parts_.resize(parts.size(), 0);
        for (size_t i = 0; i < selected.size(); ++i) {
            if (selected[i]) hidden_parts_[i] = hide ? 1u : 0u;
        }
        if (std::find(hidden_parts_.begin(), hidden_parts_.end(), 1u) == hidden_parts_.end()) {
            hidden_parts_.clear();
            node_states_.clear();
        } else {
            RefreshNodeStates(parts, nodes);
        }
    }

    void RefreshNodeStates(std::span<const CadPart> parts, std::span<const CadTreeNode> nodes) {
        node_states_.assign(nodes.size(), VisibilityState::None);
        for (size_t i = 0; i < parts.size(); ++i) {
            int32_t node = parts[i].tree_node_index;
            for (int depth = 0; depth < 64 && node >= 0 && static_cast<size_t>(node) < nodes.size(); ++depth) {
                auto& node_state = node_states_[node];
                node_state = Merge(node_state, PartHidden(i));
                node = nodes[node].parent_index;
            }
        }
    }

    static VisibilityState Merge(VisibilityState state, bool hidden) noexcept {
        const auto part_state = hidden ? VisibilityState::Hidden : VisibilityState::Visible;
        if (state == VisibilityState::None || state == part_state) return part_state;
        return VisibilityState::Mixed;
    }

    std::vector<uint8_t> hidden_parts_;
    std::vector<VisibilityState> node_states_;
};

} // namespace pulse_cad
