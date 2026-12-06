/* Unit tests for ktop.c. Run with: make test (built with ASan + UBSan). */
#define KTOP_TEST
#include "../ktop.c"

static int failures, checks;

#define CHECK(cond)                                                          \
    do {                                                                     \
        checks++;                                                            \
        if (!(cond)) {                                                       \
            failures++;                                                      \
            fprintf(stderr, "FAIL %s:%d: %s\n", __FILE__, __LINE__, #cond);  \
        }                                                                    \
    } while (0)
#define NEAR(a, b) CHECK((a) - (b) < 1e-6 && (b) - (a) < 1e-6)
#define STR(a, b) CHECK(!strcmp((a), (b)))

static const char STAT_A[] =
    "cpu  100 0 50 800 50 0 0 0 0 0\ncpu0 50 0 25 400 25 0 0 0 0 0\ncpu2 50 0 25 400 25 0 0 0 0 0\nintr 12345\n";
static const char STAT_B[] =
    "cpu  200 10 80 900 60 5 5 0 0 0\ncpu0 150 10 55 400 25 5 5 0 0 0\ncpu2 50 0 25 500 35 0 0 0 0 0\n";
static const char MEMINFO[] =
    "MemTotal:       16000000 kB\nMemFree:         4000000 kB\nMemAvailable:   10000000 kB\n"
    "Buffers:          500000 kB\nCached:          5000000 kB\nSwapCached:            0 kB\n"
    "SwapTotal:       2000000 kB\nSwapFree:        1500000 kB\nShmem:            200000 kB\n"
    "SReclaimable:     300000 kB\n";

static void test_stat(void)
{
    CpuTicks ta, tb, a[8], b[8];
    int ia[8], ib[8];
    CHECK(parse_stat(STAT_A, &ta, a, ia, 8) == 2);
    CHECK(parse_stat(STAT_B, &tb, b, ib, 8) == 2);
    CHECK(ia[0] == 0 && ia[1] == 2); /* offline cpu1: numbers are preserved */
    CHECK(ta.f[0] == 100 && ta.f[3] == 800);
    CpuUse u = cpu_use(&a[0], &b[0]);
    NEAR(cpu_total(&u), 1.0);
    NEAR(u.sys, 40.0 / 150);
    CpuUse idle = cpu_use(&a[1], &b[1]);
    NEAR(cpu_total(&idle), 0.0);
    CpuUse same = cpu_use(&a[0], &a[0]), back = cpu_use(&b[0], &a[0]);
    NEAR(cpu_total(&same), 0.0);
    NEAR(cpu_total(&back), 0.0);
    CHECK(parse_stat(STAT_A, &ta, a, ia, 1) == 1); /* capacity respected */
    CHECK(parse_stat("", &ta, a, ia, 8) == 0);
    CHECK(parse_stat("cpu  1 2\ncpu0 3", &ta, a, ia, 8) == 1 && ta.f[1] == 2 && a[0].f[0] == 3 && a[0].f[1] == 0);
}

static void test_meminfo(void)
{
    Mem m = parse_meminfo(MEMINFO);
    CHECK(m.total == 16000000 && m.cache == 5100000);
    CHECK(m.used == 16000000 - 4000000 - 500000 - 5100000);
    CHECK(m.swap_used == 500000 && m.avail == 10000000);
    Mem z = parse_meminfo("garbage");
    CHECK(z.total == 0 && z.used == 0 && z.swap_used == 0);
}

static void test_names(void)
{
    char out[96];
    parse_cpu_model("processor\t: 0\nmodel name\t: Intel(R) Core(TM) i7-9700K CPU @ 3.60GHz\n", out, sizeof out);
    STR(out, "Intel Core i7-9700K");
    parse_cpu_model("model name\t: AMD Ryzen 7 2700X Eight-Core Processor         \n", out, sizeof out);
    STR(out, "AMD Ryzen 7 2700X Eight-Core");
    parse_cpu_model("", out, sizeof out);
    STR(out, "CPU");
    parse_os_name("NAME=\"Ubuntu\"\nPRETTY_NAME=\"Ubuntu 24.04.1 LTS\"\n", out, sizeof out);
    STR(out, "Ubuntu 24.04.1 LTS");
    parse_os_name("", out, sizeof out);
    STR(out, "Linux");
    char evil[] = "a\033[2Jb\007c\x9b\td";
    sanitize(evil);
    STR(evil, "a?[2Jb?c? d");
}

static void test_formatting(void)
{
    char b[64];
    STR(human(512, b, sizeof b), "512B");
    STR(human(6366.0 * 1048576, b, sizeof b), "6.22G");
    STR(human(31.0 * (1 << 30), b, sizeof b), "31.0G");
    STR(human(131.0 * 1048576, b, sizeof b), "131M");
    STR(human(-1, b, sizeof b), "n/a");
    STR(human(1023, b, sizeof b), "1023B");
    STR(human(1048575, b, sizeof b), "1.00M"); /* not "1024K" */
    STR(human(99.96 * 1024, b, sizeof b), "100K"); /* not "100.0K" */
    fmt_uptime(59, b, sizeof b);
    STR(b, "00:00:59");
    fmt_uptime(86400 + 3661, b, sizeof b);
    STR(b, "1 day, 01:01:01");
    fmt_uptime(3 * 86400, b, sizeof b);
    STR(b, "3 days, 00:00:00");
    clk_tck = 100;
    fmt_cputime(12345, b, sizeof b);
    STR(b, "2:03.45");
    fmt_cputime(360000 + 100, b, sizeof b);
    STR(b, "1h00:01");
}

static void test_pid_stat(void)
{
    Proc p = {0};
    CHECK(parse_pid_stat("42 (we ird) )name) R 1 2 3 4 5 6 7 8 9 10 111 222 13 14 15 16 3 0 999 12345 678 0\n", &p));
    CHECK(p.pid == 42 && p.state == 'R' && p.ticks == 333 && p.start == 999 && p.rss == 678);
    STR(p.comm, "we ird) )name");
    CHECK(!parse_pid_stat("", &p));
    CHECK(!parse_pid_stat("1 (x)", &p));
    CHECK(!parse_pid_stat("1 (x) S 1 2", &p));
    CHECK(!parse_pid_stat(")( ", &p));
}

static void put_file(const char *dir, const char *name, const char *value)
{
    char path[600];
    snprintf(path, sizeof path, "%s/%s", dir, name);
    FILE *f = fopen(path, "w");
    CHECK(f != NULL);
    if (f) {
        fputs(value, f);
        fclose(f);
    }
}

static void test_sysfs(void)
{
    char root[] = "/tmp/ktop-test-XXXXXX", cmd[1200], dir[300], hw[400], path[512];
    CHECK(mkdtemp(root) != NULL);
    snprintf(cmd, sizeof cmd, "mkdir -p %s/card1/device/hwmon/hwmon3 %s/card1-DP-1 %s/card0/device %s/hwmon7",
             root, root, root, root);
    CHECK(system(cmd) == 0);
    snprintf(dir, sizeof dir, "%s/card1/device", root);
    snprintf(hw, sizeof hw, "%s/hwmon/hwmon3", dir);
    put_file(dir, "vendor", "0x1002\n");
    put_file(dir, "gpu_busy_percent", "55\n");
    put_file(dir, "mem_info_vram_used", "2147483648\n");
    put_file(dir, "mem_info_vram_total", "8589934592\n");
    put_file(hw, "temp1_input", "61000\n");
    put_file(hw, "power1_average", "120000000\n");
    put_file(hw, "power1_cap", "200000000\n");
    snprintf(path, sizeof path, "%s/card0/device", root);
    put_file(path, "vendor", "0x8086\n");

    amd_scan(root);
    CHECK(namd == 1);
    ngpus = 0;
    amd_sample();
    CHECK(ngpus == 1);
    NEAR(gpus[0].fan, -1.0); /* no fan or clock files yet */
    NEAR(gpus[0].clock, -1.0);
    put_file(hw, "pwm1", "255\n");
    put_file(hw, "freq1_input", "1500000000\n");
    ngpus = 0;
    amd_sample();
    CHECK(ngpus == 1);
    NEAR(gpus[0].util, 0.55);
    NEAR(gpus[0].mem_used, 2147483648.0);
    NEAR(gpus[0].mem_total, 8589934592.0);
    NEAR(gpus[0].temp, 61.0);
    NEAR(gpus[0].power, 120.0);
    NEAR(gpus[0].power_limit, 200.0);
    NEAR(gpus[0].fan, 100.0);
    NEAR(gpus[0].clock, 1500.0);
    STR(gpus[0].name, "AMD Radeon GPU");

    snprintf(path, sizeof path, "%s/hwmon7", root);
    put_file(path, "name", "k10temp\n");
    char temp[512];
    find_cpu_temp(root, temp, sizeof temp);
    CHECK(strstr(temp, "hwmon7/temp1_input") != NULL);
    find_cpu_temp("/nonexistent", temp, sizeof temp);
    STR(temp, "");
    amd_scan("/nonexistent");
    CHECK(namd == 0);

    snprintf(cmd, sizeof cmd, "rm -rf %s", root);
    CHECK(system(cmd) == 0);
}

static void test_gpu_procs(void)
{
    ngpu_procs = 0;
    add_gpu_proc(0, 10, 100);
    add_gpu_proc(0, 10, 300); /* compute + graphics lists overlap: keep one */
    add_gpu_proc(1, 10, 50);
    CHECK(ngpu_procs == 2 && gpu_procs[0].mem == 300);
    for (int i = 0; i < 1000; i++)
        add_gpu_proc(0, 100 + i, 1);
    CHECK(ngpu_procs == MAX_GPU_PROCS);
}

/* --------------------------------------------------------------- rendering */

static Canvas make_canvas(int w, int h)
{
    Canvas cv = {.w = w, .h = h, .limit = h};
    cv.c = malloc((size_t)w * (size_t)h * sizeof *cv.c); /* exact size: ASan catches overruns */
    canvas_clear(&cv);
    return cv;
}

/* ASCII view of a row (non-ASCII glyphs become '#') */
static void row_text(const Canvas *cv, int y, char *out)
{
    for (int x = 0; x < cv->w; x++) {
        uint16_t c = cv->c[y * cv->w + x].ch;
        out[x] = c < 128 ? (char)c : '#';
    }
    out[cv->w] = '\0';
}

static int screen_has(const Canvas *cv, const char *needle)
{
    char row[MAX_W + 1];
    for (int y = 0; y < cv->h; y++) {
        row_text(cv, y, row);
        if (strstr(row, needle))
            return 1;
    }
    return 0;
}

static void fake_state(int cores, int ng, int nprocs)
{
    memset(&sys, 0, sizeof sys);
    strcpy(sys.host, "testhost");
    strcpy(sys.os, "Ubuntu 24.04.1 LTS");
    strcpy(sys.kernel, "6.8.0-45-generic");
    strcpy(sys.cpu_model, "AMD Ryzen 7 2700X Eight-Core");
    strcpy(sys.clock, "12:34:56");
    sys.uptime = 200000;
    sys.load[0] = 1.5;
    sys.load[1] = 0.75;
    sys.load[2] = 0.25;
    sys.tasks_total = 300;
    sys.tasks_running = 2;
    sys.cpu_temp = 71;
    sys.total = (CpuUse){0.3, 0.05, 0.1, 0.01};
    sys.ncores = cores;
    for (int i = 0; i < cores; i++) {
        sys.ids[i] = i;
        sys.cores[i] = (CpuUse){(double)i / cores, 0, 0.05, 0};
    }
    sys.mem = parse_meminfo(MEMINFO);
    ngpus = ng;
    ngpu_procs = 0;
    gpu_error[0] = '\0';
    for (int i = 0; i < ng; i++) {
        gpu_clear(&gpus[i]);
        strcpy(gpus[i].name, i ? "Tesla T4" : "NVIDIA GeForce RTX 2070 SUPER");
        if (!i) {
            gpus[i] = (Gpu){"NVIDIA GeForce RTX 2070 SUPER", 0.37, 6e9, 8e9, 42, 39, 215, 0, 375};
            add_gpu_proc(0, 999999999, 6e9);
            add_gpu_proc(0, (int)getpid(), -1);
        }
    }
    free(plist.v);
    plist.v = calloc((size_t)nprocs + 1, sizeof *plist.v);
    plist.cap = nprocs + 1;
    for (int i = 0; i < nprocs; i++) {
        plist.v[i] = (Proc){.pid = 5000000 + i, .state = 'S', .cpu = (float)i, .rss = (unsigned)(nprocs - i) * 100};
        snprintf(plist.v[i].comm, sizeof plist.v[i].comm, "fake%d", i);
    }
    plist.n = nprocs;
    procs_sort();
    hist_cpu.len = hist_cpu.head = 0;
    for (int i = 0; i < HISTORY + 50; i++) { /* wraps the ring */
        hist_push(&hist_cpu, (i % 100) / 100.0);
        hist_push(&hist_mem, 0.5);
        for (int g = 0; g < ng; g++)
            hist_push(&hist_gpu[g], -1);
    }
}

static void test_layout(void)
{
    static const int cores[] = {1, 2, 4, 16, 64, 128, MAX_CPUS}, widths[] = {1, 20, 39, 40, 60, 80, 89, 90, 120, 200, 300, MAX_W};
    static const int heights[] = {1, 8, 11, 12, 16, 24, 40, 60, 100};
    for (size_t c = 0; c < sizeof cores / sizeof *cores; c++)
        for (int ng = 0; ng <= 2; ng += 1)
            for (size_t w = 0; w < sizeof widths / sizeof *widths; w++)
                for (size_t h = 0; h < sizeof heights / sizeof *heights; h++) {
                    fake_state(cores[c], ng, 30);
                    opt.blocks = (int)(h & 1);
                    opt.help = (int)(w & 1);
                    opt.paused = (int)(c & 1);
                    opt.scroll = (int)(h * 17);
                    Canvas cv = make_canvas(widths[w], heights[h]);
                    render(&cv);
                    free(cv.c);
                }
    opt.blocks = opt.help = opt.paused = opt.scroll = 0;
    CHECK(1);
}

static void test_content(void)
{
    fake_state(16, 2, 30);
    Canvas cv = make_canvas(120, 60);
    render(&cv);
    const char *needles[] = {"testhost", "CPU", "Avg[", "Mem[", "Swp[", "GPU0", "RTX 2070", "Util[", "VRAM[",
                             "Tesla T4", "999999999", "15[", "F10", "Load 1.50 0.75 0.25", "COMMAND", "[fake29]",
                             "up 2 days, 07:33:20", "Power 39W / 215W", "100%"};
    for (size_t i = 0; i < sizeof needles / sizeof *needles; i++) {
        checks++;
        if (!screen_has(&cv, needles[i])) {
            failures++;
            fprintf(stderr, "FAIL: screen is missing '%s'\n", needles[i]);
        }
    }
    char row[MAX_W + 1];
    row_text(&cv, 59, row);
    CHECK(!strncmp(row, "F1Help", 6));

    /* every GPU absent and no driver: the section disappears */
    fake_state(4, 0, 5);
    render(&cv);
    CHECK(!screen_has(&cv, "GPU"));
    strcpy(gpu_error, "NVML: Driver/library version mismatch");
    render(&cv);
    CHECK(screen_has(&cv, "version mismatch"));

    opt.help = 1;
    render(&cv);
    CHECK(screen_has(&cv, "toggle this help") && screen_has(&cv, "press any key to close"));
    opt.help = 0;
    free(cv.c);

    cv = make_canvas(40, 12);
    fake_state(16, 1, 30);
    render(&cv);
    row_text(&cv, 11, row);
    CHECK(!strncmp(row, "F1Help", 6)); /* panels never overwrite the footer */
    free(cv.c);

    cv = make_canvas(30, 8);
    render(&cv);
    CHECK(screen_has(&cv, "Terminal too small") || screen_has(&cv, "minal too small"));
    free(cv.c);

    fake_state(16, 1, 30);
    cv = make_canvas(100, 200);
    int rows = render_once(&cv);
    CHECK(rows > 15 && rows < 60);
    free(cv.c);
}

static void test_scroll_and_sort(void)
{
    fake_state(2, 0, 100);
    opt.graphs = 0;
    Canvas cv = make_canvas(100, 24);
    sort_by_mem = 0;
    procs_sort();
    CHECK(plist.v[porder[0]].pid == 5000099);
    CHECK(handle_key('M', 5) == 1);
    CHECK(plist.v[porder[0]].pid == 5000000);
    handle_key('P', 5);
    handle_key(K_PGDN, 1000);
    render(&cv);
    CHECK(opt.scroll > 0 && opt.scroll < 100); /* clamped to the last page */
    CHECK(screen_has(&cv, "[fake0]"));
    handle_key(K_HOME, 5);
    handle_key(K_END, 5);
    render(&cv);
    CHECK(opt.scroll > 0 && opt.scroll < 100 && screen_has(&cv, "[fake0]"));
    handle_key(K_HOME, 5);
    handle_key(K_UP, 5);
    CHECK(opt.scroll == 0);
    opt.graphs = 1;
    free(cv.c);
}

static void test_bar_and_graph(void)
{
    char row[MAX_W + 1];
    Canvas cv = make_canvas(60, 3);
    Seg s[] = {{0.25, S_USER}, {0.25, S_CACHE}};
    bar(&cv, 0, 0, 45, "Mem", 3, s, 2, "x");
    row_text(&cv, 0, row);
    CHECK(!strncmp(row, "Mem[||||||||||||||||||||                   x]", 45));
    CHECK(cv.c[4].st == S_USER && cv.c[23].st == S_CACHE && row[45] == ' ');
    Seg over[] = {{0.9, S_USER}, {0.9, S_SYS}, {-5, S_STEAL}};
    bar(&cv, 0, 1, 20, "0", 1, over, 3, "180%");
    row_text(&cv, 1, row);
    CHECK(row[19] == ']' && row[20] == ' ');
    for (int w = 0; w < 8; w++) {
        canvas_clear(&cv);
        bar(&cv, 0, 0, w, "Avg", 3, s, 2, "50%");
        row_text(&cv, 0, row);
        for (int x = w; x < 60; x++)
            CHECK(row[x] == ' ');
    }
    History h = {0};
    hist_push(&h, 0);
    hist_push(&h, 0.5);
    hist_push(&h, 1.0);
    canvas_clear(&cv);
    draw_graph(&cv, 0, 0, 8, 2, &h);
    CHECK(cv.c[7].ch == glyphs_utf8.eighths[8] && cv.c[6].ch == ' ');
    CHECK(cv.c[60 + 7].ch == glyphs_utf8.eighths[8] && cv.c[60 + 6].ch == glyphs_utf8.eighths[8]);
    free(cv.c);
}

static void test_keys(void)
{
    static const struct { const char *seq; int used, key; } cases[] = {
        {"q", 1, 'q'},          {"\033OP", 3, K_F1},     {"\033[11~", 5, K_F1},  {"\033[[A", 4, K_F1},
        {"\033OQ", 3, K_F2},    {"\033[13~", 5, K_F3},   {"\033OS", 3, K_F4},    {"\033[[D", 4, K_F4},
        {"\033[21~", 5, K_F10}, {"\033[A", 3, K_UP},     {"\033OB", 3, K_DOWN},  {"\033[5~", 4, K_PGUP},
        {"\033[6~", 4, K_PGDN}, {"\033[H", 3, K_HOME},   {"\033[1~", 4, K_HOME}, {"\033[1;5A", 6, K_UP},
        {"\033x", 2, K_OTHER},  {"\033\033", 1, K_ESC},  {"\033[200~", 6, K_OTHER},
        {"\033[F", 3, K_END},   {"\033OF", 3, K_END},    {"\033[4~", 4, K_END},  {"\033[8~", 4, K_END},
    };
    for (size_t i = 0; i < sizeof cases / sizeof *cases; i++) {
        int key = 0;
        const unsigned char *s = (const unsigned char *)cases[i].seq;
        int len = (int)strlen(cases[i].seq);
        CHECK(parse_key(s, len, &key) == cases[i].used);
        CHECK(key == cases[i].key);
        /* every truncation of a sequence must ask for more, never read past it */
        for (int n = 0; n < cases[i].used && cases[i].key != K_ESC; n++) {
            unsigned char *cut = malloc((size_t)n + 1);
            memcpy(cut, s, (size_t)n);
            CHECK(parse_key(cut, n, &key) == 0);
            free(cut);
        }
    }
    opt.delay = 1.0;
    for (int i = 0; i < 100; i++)
        handle_key('-', 1);
    NEAR(opt.delay, MIN_DELAY);
    for (int i = 0; i < 100; i++)
        handle_key('+', 1);
    NEAR(opt.delay, 10.0);
    opt.delay = 60;
    handle_key('+', 1);
    NEAR(opt.delay, 60.0);
    opt.delay = 1.0;
    CHECK(handle_key('q', 1) == 0 && handle_key(K_ESC, 1) == 0 && handle_key(K_F10, 1) == 0);
    handle_key('h', 1);
    CHECK(opt.help == 1);
    CHECK(handle_key('q', 1) == 1 && opt.help == 0); /* any key only closes help */
}

static void test_diff(void)
{
    Canvas cv = make_canvas(10, 2);
    Cell shown[20];
    Buf out = {0};
    text(&cv, 0, 0, S_NONE, "hello");
    diff_frame(&out, &cv, shown, 1);
    CHECK(out.len > 5);
    out.len = 0;
    diff_frame(&out, &cv, shown, 0);
    CHECK(out.len == 0); /* unchanged screen: nothing is sent */
    put(&cv, 3, 1, S_NONE, 0x2588);
    diff_frame(&out, &cv, shown, 0);
    buf_add(&out, "", 1);
    STR(out.p, "\033[2;4H\033[0m\xe2\x96\x88\033[0m");
    out.len = 0;
    print_rows(&out, &cv, 2, 0);
    buf_add(&out, "", 1);
    STR(out.p, "hello\n   \xe2\x96\x88\n");
    /* on one row: a short gap in the same style is repeated, a long one is a column jump */
    out.len = 0;
    put(&cv, 0, 0, S_NONE, 'j');
    put(&cv, 2, 0, S_NONE, 'L');
    put(&cv, 9, 0, S_NONE, '!');
    diff_frame(&out, &cv, shown, 0);
    buf_add(&out, "", 1);
    STR(out.p, "\033[1;1H\033[0mjeL\033[10G!\033[0m");
    free(out.p);
    free(cv.c);
}

static void test_live(void)
{
    opt.gpu = 1;
    opt.procs = 1;
    sys_init();
    procs_reset();
    free(plist.v);
    free(pprev.v);
    memset(&plist, 0, sizeof plist);
    memset(&pprev, 0, sizeof pprev);
    ngpus = 0;
    gpu_error[0] = '\0';
    nvml_open(); /* real driver if there is one, a no-op otherwise */
    amd_scan("/sys/class/drm");
    sys_sample();
    volatile double x = 0;
    for (double end = mono_now() + 0.4; mono_now() < end;)
        x = x + 1;
    sys_sample();
    CHECK(sys.ncores > 0 && sys.mem.total > 0 && sys.tasks_total > 0 && sys.uptime > 0);
    int self = 0;
    for (int i = 0; i < plist.n; i++)
        if (plist.v[i].pid == getpid())
            self = plist.v[i].cpu > 30 && plist.v[i].rss > 0;
    CHECK(self); /* we were busy, and the delta shows it */
    Canvas cv = make_canvas(100, 40);
    render(&cv);
    CHECK(screen_has(&cv, "Mem["));
    free(cv.c);
    for (int i = 0; i < ngpus; i++)
        CHECK(gpus[i].name[0] && (gpus[i].mem_total < 0 || gpus[i].mem_used <= gpus[i].mem_total));
    nvml_close();
}

static void test_demo(void)
{
    opt.gpu = opt.procs = opt.graphs = 1;
    demo_init();
    CHECK(demo_mode == 1);
    STR(sys.host, "demo-gpu-box");
    for (int rep = 0; rep < 3; rep++) {
        sys_sample();
        CHECK(sys.ncores == 16 && ngpus == 2 && ngpu_procs == 3 && plist.n > 50);
        CHECK(cpu_total(&sys.total) > 0.2 && cpu_total(&sys.total) <= 1.0);
        CHECK(sys.mem.used + sys.mem.buffers + sys.mem.cache <= sys.mem.total);
        for (int i = 0; i < sys.ncores; i++)
            CHECK(cpu_total(&sys.cores[i]) >= 0 && cpu_total(&sys.cores[i]) <= 1.0);
        for (int i = 0; i < ngpus; i++)
            CHECK(gpus[i].util >= 0 && gpus[i].util <= 1 && gpus[i].mem_used < gpus[i].mem_total &&
                  gpus[i].power < gpus[i].power_limit && gpus[i].clock < 2600);
        struct timespec ts = {0, 20000000L};
        nanosleep(&ts, NULL);
    }
    STR(user_name(1000), "maya");
    char cmd[64];
    read_cmdline(48377, cmd, sizeof cmd);
    CHECK(!strncmp(cmd, "python3 -m vllm", 15));
    read_cmdline(48222, cmd, sizeof cmd); /* a data-loader worker shows its parent's command */
    CHECK(!strncmp(cmd, "python3 train.py", 16));
    read_cmdline(2, cmd, sizeof cmd);
    STR(cmd, ""); /* kernel threads have no command line */

    Canvas cv = make_canvas(140, 50);
    render(&cv);
    const char *needles[] = {"demo-gpu-box", "RTX 4090", "GPU1", "train.py", "maya", "vllm", "ollama", "DEMO"};
    for (size_t i = 0; i < sizeof needles / sizeof *needles; i++) {
        checks++;
        if (!screen_has(&cv, needles[i])) {
            failures++;
            fprintf(stderr, "FAIL: demo screen is missing '%s'\n", needles[i]);
        }
    }
    free(cv.c);

    handle_key('t', 5); /* hiding and showing the list works without /proc */
    handle_key('t', 5);
    CHECK(plist.n > 50);
    demo_mode = 0;
}

int main(void)
{
    (void)usage;
    (void)locale_is_utf8;
    (void)run_tui;
    (void)run_once;
    test_stat();
    test_meminfo();
    test_names();
    test_formatting();
    test_pid_stat();
    test_sysfs();
    test_gpu_procs();
    test_layout();
    test_content();
    test_scroll_and_sort();
    test_bar_and_graph();
    test_keys();
    test_diff();
    test_live();
    test_demo();
    free(plist.v);
    free(pprev.v);
    free(porder);
    if (procdir)
        closedir(procdir);
    printf("%d checks, %d failures\n", checks, failures);
    return failures != 0;
}
