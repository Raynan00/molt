// Focus: lines like "25m deep work". The latest one becomes a timer; finished sessions are counted per day.
static void focus(const molt::Context& ctx, molt::Ui& ui) {
    int minutes = 0, planned = 0;
    std::string label;
    for (const std::string& item : ctx.items()) {
        char* unit = nullptr;
        long n = std::strtol(item.c_str(), &unit, 10);
        std::string_view rest = unit;
        if (n < 1 || n > 600 || rest.empty() || rest[0] != 'm') continue;
        size_t space = rest.find(' ');
        std::string_view suffix = rest.substr(0, space);
        if (suffix != "m" && suffix != "min" && suffix != "mins") continue;
        minutes = int(n);
        planned += minutes;
        label = space == rest.npos ? "Focus" : std::string(rest.substr(space + 1));
    }
    if (!minutes) return;

    ui.card("Focus", [&] {
        std::string key = "focus:" + ctx.today;
        double done = ctx.number(key);
        if (ui.timer("focus-timer", label, minutes * 60)) ui.set_state(key, std::to_string(done += minutes));
        ui.progress(molt::format_number(done) + " of " + std::to_string(planned) + " min today", done / planned);
    });
}
