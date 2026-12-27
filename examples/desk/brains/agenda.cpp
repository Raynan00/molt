// Up next: lines starting with "todo", "[ ]" or an ISO date become a checklist; links are counted.
static void agenda(const molt::Context& ctx, molt::Ui& ui) {
    molt::Strings tasks;
    int links = 0, done = 0;
    for (const std::string& item : ctx.items()) {
        if (item.contains("https://") || item.contains("http://")) ++links;
        bool date = item.size() > 11 && item[4] == '-' && item[7] == '-' && item[10] == ' ' && std::isdigit((unsigned char)item[0]);
        if (item.starts_with("todo ")) tasks.push_back(item.substr(5));
        else if (item.starts_with("[ ] ")) tasks.push_back(item.substr(4));
        else if (date) tasks.push_back(item.substr(11) + (item.starts_with(ctx.today) ? "  ·  today" : "  ·  " + item.substr(5, 5)));
    }
    if (tasks.empty() && !links) return;

    ui.card("Up next", [&] {
        for (auto& task : tasks) done += ui.checklist_item("task:" + task, task);
        if (tasks.size() > 1) ui.progress(std::to_string(done) + " of " + std::to_string(tasks.size()) + " done", double(done) / tasks.size());
        if (links) ui.badge(std::to_string(links) + (links == 1 ? " link saved" : " links saved"));
    });
}
