// ./a.out

#include <bits/stdc++.h>
#include <dirent.h>
#include <sys/types.h>
#include <sys/stat.h>
#include <unistd.h>
#include <signal.h>
#include <thread>
#include <atomic>
#include <iomanip>

using ull = unsigned long long;
using namespace std;

struct ProcSample {
    pid_t pid;
    string name;
    ull total_time_jiffies; // utime + stime
    long rss_pages;
};

struct ProcUsage {
    pid_t pid;
    string name;
    double cpu_percent;
    long rss_kb;
};

// read whole file into string
static bool readFile(const string &path, string &out) {
    ifstream f(path);
    if (!f.is_open()) return false;
    std::ostringstream ss;
    ss << f.rdbuf();
    out = ss.str();
    return true;
}

// parse total jiffies from /proc/stat (first line "cpu ...")
bool readTotalJiffies(ull &total) {
    string s;
    if (!readFile("/proc/stat", s)) return false;
    istringstream iss(s);
    string cpu;
    iss >> cpu;
    if (cpu.substr(0,3) != "cpu") return false;
    ull x, sum = 0;
    while (iss >> x) sum += x;
    total = sum;
    return true;
}

// parse /proc/[pid]/stat carefully (comm is inside parentheses)
bool readProcStat(pid_t pid, ProcSample &ps) {
    string path = "/proc/" + to_string(pid) + "/stat";
    string s;
    if (!readFile(path, s)) return false;

    // find closing ')' that ends comm (program name)
    size_t rparen = s.rfind(')');
    if (rparen == string::npos) return false;
    size_t lparen = s.find('(');
    string comm = "";
    if (lparen != string::npos && lparen < rparen) {
        comm = s.substr(lparen+1, rparen - lparen - 1);
    }

    // tokens after rparen+2 start (since a space after ')')
    string rest = s.substr(rparen + 2);
    istringstream iss(rest);
    // fields per proc(5) after comm:
    // state (1), ppid, pgrp, session, tty_nr, tpgid, flags, minflt, cminflt,
    // majflt, cmajflt, utime(14), stime(15), cutime, cstime, priority, nice, num_threads, itrealvalue,
    // starttime(22), vsize(23), rss(24) ...
    // but because we removed comm, the indices shift: utime will be field 13 (0-based) from rest tokens
    vector<string> fields;
    string token;
    while (iss >> token) fields.push_back(token);

    if (fields.size() < 24) return false;

    // utime is fields[13], stime fields[14] (0-based)
    ull utime = stoull(fields[13]);
    ull stime = stoull(fields[14]);
    long rss = stol(fields[23]); // rss in pages

    ps.pid = pid;
    ps.name = comm;
    ps.total_time_jiffies = utime + stime;
    ps.rss_pages = rss;
    return true;
}

// collect one snapshot of all processes
vector<ProcSample> collectSnapshot() {
    vector<ProcSample> res;
    DIR *d = opendir("/proc");
    if (!d) return res;
    struct dirent *entry;
    while ((entry = readdir(d)) != nullptr) {
        if (entry->d_type != DT_DIR) continue;
        string name = entry->d_name;
        if (!all_of(name.begin(), name.end(), ::isdigit)) continue;
        pid_t pid = stoi(name);
        ProcSample ps;
        if (readProcStat(pid, ps)) {
            res.push_back(ps);
        }
    }
    closedir(d);
    return res;
}

// convert vector<ProcSample> to map pid->ProcSample for fast lookup
unordered_map<pid_t, ProcSample> toMap(const vector<ProcSample>& v) {
    unordered_map<pid_t, ProcSample> m;
    m.reserve(v.size()*2);
    for (auto &p : v) m[p.pid] = p;
    return m;
}

vector<ProcUsage> computeUsage(const vector<ProcSample>& s1, const vector<ProcSample>& s2, ull total1, ull total2, int page_size_kb, int topN=20) {
    unordered_map<pid_t, ProcSample> m1 = toMap(s1);
    vector<ProcUsage> usages;
    ull totalDelta = (total2 > total1) ? (total2 - total1) : 1;
    for (auto &p2 : s2) {
        auto it = m1.find(p2.pid);
        if (it == m1.end()) continue; // new process, skip or include with small delta
        ull procDelta = (p2.total_time_jiffies > it->second.total_time_jiffies) ? (p2.total_time_jiffies - it->second.total_time_jiffies) : 0;
        double cpuPct = 100.0 * ((double)procDelta / (double)totalDelta);
        long rss_kb = p2.rss_pages * page_size_kb;
        usages.push_back({p2.pid, p2.name, cpuPct, rss_kb});
    }
    // sort by cpu desc then rss desc
    sort(usages.begin(), usages.end(), [](const ProcUsage &a, const ProcUsage &b){
        if (fabs(a.cpu_percent - b.cpu_percent) > 1e-9) return a.cpu_percent > b.cpu_percent;
        return a.rss_kb > b.rss_kb;
    });
    if ((int)usages.size() > topN) usages.resize(topN);
    return usages;
}

void clearConsole() {
    // ANSI clear
    cout << "\033[2J\033[H";
}

int main() {
    cout << "Simple System Monitor (Console)\n";
    cout << "Press Ctrl+C to quit. Type `k <pid>` + Enter to send SIGTERM to a process.\n\n";

    int interval = 2; // seconds between samples
    int topN = 20;
    int page_size_kb = sysconf(_SC_PAGESIZE) / 1024; // e.g., 4 KB => 4

    // For interactive kill commands, run a separate thread to read user input without blocking main loop.
    atomic<pid_t> kill_request(0);
    atomic<bool> should_exit(false);

    thread input_thread([&](){
        string line;
        while (!should_exit.load()) {
            if (!std::getline(cin, line)) { // EOF or error
                // allow exit
                should_exit.store(true);
                break;
            }
            // trim
            stringstream ss(line);
            string cmd;
            ss >> cmd;
            if (cmd == "k") {
                pid_t pid;
                if (ss >> pid) {
                    kill_request.store(pid);
                } else {
                    cout << "Usage: k <pid>\n";
                }
            } else if (cmd == "q" || cmd == "quit" || cmd == "exit") {
                should_exit.store(true);
                break;
            } else if (cmd.size() == 0) {
                continue;
            } else {
                cout << "Unknown command. Supported: k <pid>, q\n";
            }
        }
    });

    // initial snapshot
    ull total1 = 0, total2 = 0;
    readTotalJiffies(total1);
    auto snap1 = collectSnapshot();
    while (!should_exit.load()) {
        // sleep for interval but check kill_request periodically
        for (int i=0;i<interval;i++){
            if (should_exit.load()) break;
            std::this_thread::sleep_for(std::chrono::seconds(1));
            // handle kill requests immediately if any
            pid_t req = kill_request.exchange(0);
            if (req > 0) {
                if (kill(req, SIGTERM) == 0) {
                    cout << "Sent SIGTERM to " << req << "\n";
                } else {
                    perror(("Failed to kill " + to_string(req)).c_str());
                }
            }
        }
        if (should_exit.load()) break;

        readTotalJiffies(total2);
        auto snap2 = collectSnapshot();

        auto usages = computeUsage(snap1, snap2, total1, total2, page_size_kb, topN);

        // Display
        clearConsole();
        cout << "Simple System Monitor (console) — refresh every " << interval << "s\n";
        cout << left << setw(8) << "PID" << setw(25) << "NAME" << setw(10) << "CPU(%)" << setw(12) << "MEM(KB)" << "\n";
        cout << string(60, '-') << "\n";
        cout << fixed << setprecision(2);
        for (auto &u : usages) {
            string nm = u.name;
            if ((int)nm.size() > 22) nm = nm.substr(0,22) + "..";
            cout << setw(8) << u.pid << setw(25) << nm << setw(10) << u.cpu_percent << setw(12) << u.rss_kb << "\n";
        }
        cout << "\nCommands: k <pid> (kill), q (quit)\n";

        // swap snapshots for next iteration
        snap1.swap(snap2);
        total1 = total2;
    }

    should_exit.store(true);
    if (input_thread.joinable()) input_thread.join();
    cout << "Exiting.\n";
    return 0;
}
