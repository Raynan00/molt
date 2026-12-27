// Expenses: lines like "groceries 28k" or "netflix $12", but not a rate like "$50/hr". One total per currency, never converted.
static void expenses(const molt::Context& ctx, molt::Ui& ui) {
    struct Sum { double total = 0; int count = 0; };
    std::map<std::string, Sum> sums;
    std::vector<molt::Strings> rows;
    std::vector<double> trend;
    bool in_list = false;  // a bare "coffee 800" counts when it follows another expense
    for (const std::string& item : ctx.items()) {
        auto entry = molt::parse_entry(item);
        molt::Number n = entry.numbers.size() == 1 ? entry.numbers[0] : molt::Number{};
        bool currency = !n.unit.empty() && !std::isalnum((unsigned char)n.unit[0]) && !n.unit.contains('/'), k = n.unit.empty() && item.ends_with('k');
        in_list = !entry.name.empty() && n.value > 0 && (currency || k || (in_list && n.unit.empty()));
        if (!in_list) continue;
        auto& sum = sums[n.unit];
        sum.total += n.value;
        ++sum.count;
        rows.push_back({entry.name, molt::with_unit(n.value, n.unit)});
        if (n.unit.empty()) trend.push_back(n.value);
    }
    if (rows.empty()) return;

    ui.card("Expenses", [&] {
        for (auto& [currency, sum] : sums)
            ui.stat(currency.empty() ? "Total" : "Total in " + currency, currency + molt::format_number(sum.total),
                    std::to_string(sum.count) + (sum.count == 1 ? " item" : " items"));
        if (trend.size() > 2) ui.sparkline(trend);
        if (rows.size() > 6) rows.erase(rows.begin(), rows.end() - 6);
        ui.table(rows);
    });
}
