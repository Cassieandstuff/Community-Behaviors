#include <config/compat/LateHooks.h>

#include <algorithm>

namespace CB::config::compat {

    std::vector<LateHook> ParseLateHooks(std::string_view text)
    {
        std::vector<LateHook> out;
        while (!text.empty()) {
            const std::size_t end  = (std::min)(text.find('\n'), text.size());
            std::string_view  line = text.substr(0, end);
            text.remove_prefix((std::min)(end + 1, text.size()));
            if (!line.empty() && line.back() == '\r') line.remove_suffix(1);
            if (line.empty() || line.front() == '#') continue;
            const std::size_t tab = line.find('\t');
            if (tab == std::string_view::npos || tab == 0 || tab + 1 >= line.size()) continue;
            out.push_back({ std::string(line.substr(0, tab)), std::string(line.substr(tab + 1)) });
        }
        return out;
    }

    std::string FormatLateHooks(const std::vector<LateHook>& hooks)
    {
        std::string out = "# Modules Community Behaviors caught hooking where the game puts behavior graphs together, too late to switch\n"
                          "# itself off that launch. While the same file is installed, it stays off from the start. Written by CB.\n";
        for (const LateHook& h : hooks) out += h.file + '\t' + h.hash + '\n';
        return out;
    }

    LateHookCheck CheckLateHooks(const std::vector<LateHook>& hooks, const std::function<std::optional<std::string>(std::string_view file)>& hashNow)
    {
        LateHookCheck out;
        for (const LateHook& h : hooks) {
            const auto now = hashNow(h.file);
            (now && *now == h.hash ? out.still : out.dropped).push_back(h);
        }
        return out;
    }

    std::vector<LateHook> RememberLateHook(std::vector<LateHook> hooks, LateHook hook)
    {
        std::erase_if(hooks, [&](const LateHook& h) { return h.file == hook.file; });
        hooks.push_back(std::move(hook));
        return hooks;
    }

}  // namespace CB::config::compat
