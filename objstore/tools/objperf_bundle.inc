// Private same-executable protocol. No user-selectable manifest, journal or writer arguments.
struct verification_t {
    char bucket[64], region[64], prefix[64], pins[2][65];
    unsigned port, elements, width, updates, requests;
    unsigned long long bytes;
    timer_t_::time_point deadline;
};
static_assert(std::is_trivially_copyable_v<verification_t> &&
              std::is_trivially_copyable_v<objstore::http_totals_t>);

int
bundle_child()
{
    verification_t v{};
    ucred peer{};
    socklen_t len = sizeof peer;
    struct stat parent{}, self{};
    check(getsockopt(0, SOL_SOCKET, SO_PEERCRED, &peer, &len) == 0 && peer.pid == getppid() &&
              stat(("/proc/" + std::to_string(peer.pid) + "/exe").c_str(), &parent) == 0 &&
              stat("/proc/self/exe", &self) == 0 && parent.st_dev == self.st_dev && parent.st_ino == self.st_ino &&
              recv(0, &v, sizeof v, MSG_TRUNC) == sizeof v,
          "missing bundle parent");
    workload_t w;
    w.elements = v.elements;
    w.width = v.width;
    w.updates = v.updates;
    check(w.elements && w.elements <= 1048576 && w.updates <= 1 &&
              (!w.updates || (w.width && w.width < w.elements)) &&
              (v.port || (w.elements == 1048576 && w.width == 1024)) &&
              !v.bucket[63] && !v.region[63] && !v.prefix[63], "bad bundle workload");
    std::vector<std::string> pins;
    for (unsigned i = 0; i <= w.updates; ++i) {
        check(!v.pins[i][64] && objstore::validate_object_id(v.pins[i]) &&
                  (!i || pins.front() != v.pins[i]), "bad bundle pin");
        pins.emplace_back(v.pins[i]);
    }
    const auto left = std::chrono::duration_cast<std::chrono::milliseconds>(v.deadline - timer_t_::now());
    check(left.count() > 0 && left.count() <= 300000, "bundle deadline");
    alarm(unsigned((left.count() + 999) / 1000));
    m7_s3::live_write_config_t run{v.bucket, v.region, v.prefix, false, v.port};
    run.objperf = true;
    run.max_requests = v.requests;
    run.max_bytes = v.bytes;
    run.max_retries = 0;
    run.timeout_ms = unsigned(left.count());
    objperf::writer_http_t http;
    http.start();
    os_store_t reader;
    reader.read_only = true;
    reader.backend = m7_s3::s3_slot_store_t::open(run, true);
    check(reader.backend && !reader.backend->capabilities().writable_refs, "attach read-only bundle");
    verify_versions(&reader, w, pins, [](size_t) {});
    verify_tip(&reader, pins.back());
    reader.backend.reset();
    const auto result = http.snapshot();
    check(send(0, &result, sizeof result, MSG_NOSIGNAL) == sizeof result, "send bundle result");
    return 0;
}

void
verify_bundle(const target_t &target, workload_t w, const std::vector<std::string> &pins,
              objperf::writer_http_t &http)
{
    const auto used = http.snapshot();
    const auto bytes = used.request_bytes + used.response_bytes;
    check(used.put && used.requests() < target.limits.max_requests && bytes < target.limits.max_bytes,
          "no bundle verification budget");
    verification_t v{};
    save_text(v.bucket, target.bucket);
    save_text(v.region, target.region);
    save_text(v.prefix, target.prefix);
    v.port = target.port;
    v.elements = w.elements;
    v.width = w.width;
    v.updates = w.updates;
    v.requests = target.limits.max_requests - used.requests();
    v.bytes = target.limits.max_bytes - bytes;
    v.deadline = target.deadline;
    check(pins.size() == w.updates + 1 && pins.size() <= 2, "bad bundle pin count");
    for (size_t i = 0; i < pins.size(); ++i)
        save_text(v.pins[i], pins[i]);

    int fd[2];
    check(socketpair(AF_UNIX, SOCK_SEQPACKET | SOCK_CLOEXEC, 0, fd) == 0, "bundle socketpair");
    posix_spawn_file_actions_t actions;
    pid_t pid{};
    char exe[] = "/proc/self/exe", mode[] = "--mode=write", child[] = "--internal-bundle-reader";
    char *args[] = {exe, mode, child, nullptr};
    int rc = posix_spawn_file_actions_init(&actions);
    if (!rc) {
        rc = posix_spawn_file_actions_adddup2(&actions, fd[1], STDIN_FILENO);
        if (!rc)
            rc = posix_spawn(&pid, exe, &actions, nullptr, args, environ);
        posix_spawn_file_actions_destroy(&actions);
    }
    close(fd[1]);
    objstore::http_totals_t result{};
    bool received = !rc && send(fd[0], &v, sizeof v, MSG_NOSIGNAL) == sizeof v &&
                    recv(fd[0], &result, sizeof result, MSG_TRUNC) == sizeof result;
    close(fd[0]);
    check(!rc, "spawn bundle reader");
    int status{};
    pid_t waited;
    do {
        waited = waitpid(pid, &status, 0);
    } while (waited < 0 && errno == EINTR);
    check(waited == pid && WIFEXITED(status) && !WEXITSTATUS(status) && received &&
              result.requests() <= v.requests && result.response_bytes <= v.bytes && timer_t_::now() < v.deadline,
          "fresh-process bundle verification failed");
    http.add_verification(result);
    std::fprintf(stderr, "bundle verified by read-only process pid=%ld\n", long(pid));
}
