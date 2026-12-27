// Focus, for someone paid by the hour: a rate such as "$50/hr" anywhere in the notes runs along with the timer.
static void focus(const molt::Context& ctx, molt::Ui& ui) {
    using namespace molt;
    int minutes = 0, planned = 0;
    double rate = 0;
    std::string label, unit;
    for (const Entry& e : entries(ctx)) {
        for (const Number& n : e.numbers)
            if (n.value > 0 && (n.unit.ends_with("/hr") || n.unit.ends_with("/h") || n.unit.ends_with("/hour")) && n.unit[0] != '/') rate = n.value, unit = n.unit;
        auto length = e.get({"m", "min"});
        if (!length || *length < 1 || *length > 600 || e.numbers.size() > 1) continue;
        minutes = int(*length);
        planned += minutes;
        label = e.name;
    }
    if (!minutes) return;

    ui.card("Focus", [&] {
        std::string key = "focus:" + ctx.today;
        double done = ctx.number(key);
        if (ui.timer("focus-timer", label, minutes * 60)) ui.set_state(key, std::to_string(done += minutes));
        ui.progress(format_number(done) + " of " + std::to_string(planned) + " min today", done / planned);
        if (rate <= 0) return;
        ui.stat("Earned", with_unit(ctx.elapsed("focus-timer") / 3600 * rate, unit.substr(0, unit.find('/')), true));
        ui.badge(with_unit(rate, unit));
    });
}
