#include <iostream>
#include <string>
#include <vector>
#include <thread>
#include <atomic>
#include <mutex>
#include <chrono>
#include <random>
#include <sstream>
#include <fstream>
#include <dirent.h>
#include <unistd.h>
#include <sys/types.h>
#include <errno.h>
#include <cstring>
#include "../include/httplib.h"

std::atomic<bool> g_time_to_stop{false};
std::atomic<long long> g_successful_requests{0};
std::atomic<long long> g_failed_requests{0};
std::mutex g_metrics_mutex;
double g_total_response_time_ms = 0.0;

const int POPULAR_KEY_RANGE = 100;
const int MIX_GET_PERCENT = 80;
const int PUT_DELETE_PERCENT = 10;

// ---------------------------------------------------------------------------
// Random String Generator
// ---------------------------------------------------------------------------
std::string generate_random_string(std::mt19937& rng, int length) {
    const std::string chars = "abcdefghijklmnopqrstuvwxyzABCDEFGHIJKLMNOPQRSTUVWXYZ0123456789";
    std::uniform_int_distribution<> dist(0, (int)chars.length() - 1);
    std::string result;
    result.reserve(length);
    for (int i = 0; i < length; ++i)
        result += chars[dist(rng)];
    return result;
}

// ---------------------------------------------------------------------------
// Simple system-wide CPU Utilization
// ---------------------------------------------------------------------------
struct CpuSnapshot {
    unsigned long long user = 0, nice = 0, system = 0, idle = 0;
    unsigned long long iowait = 0, irq = 0, softirq = 0, steal = 0;
};

CpuSnapshot read_cpu_snapshot() {
    std::ifstream f("/proc/stat");
    CpuSnapshot snap;
    std::string cpu;

    if (!f.is_open()) return snap;

    f >> cpu >> snap.user >> snap.nice >> snap.system >> snap.idle
      >> snap.iowait >> snap.irq >> snap.softirq >> snap.steal;

    return snap;
}

double calculate_cpu_usage(const CpuSnapshot &before, const CpuSnapshot &after) {
    unsigned long long idle_before = before.idle + before.iowait;
    unsigned long long idle_after  = after.idle  + after.iowait;

    unsigned long long nonidle_before =
        before.user + before.nice + before.system +
        before.irq + before.softirq + before.steal;

    unsigned long long nonidle_after =
        after.user + after.nice + after.system +
        after.irq + after.softirq + after.steal;

    unsigned long long total_before = idle_before + nonidle_before;
    unsigned long long total_after  = idle_after  + nonidle_after;

    unsigned long long total_diff = total_after - total_before;
    unsigned long long idle_diff  = idle_after - idle_before;

    if (total_diff == 0) return 0.0;

    return (double)(total_diff - idle_diff) / total_diff * 100.0;
}

// ---------------------------------------------------------------------------
// Helper for warm-up
// ---------------------------------------------------------------------------
bool key_exists(httplib::Client& cli, const std::string& key) {
    auto res = cli.Get("/read?key=" + key);
    return res && (res->status == 200);
}

void warm_up_popular_keys(const std::string& server_addr) {
    std::cout << "Starting automatic cache warm-up..." << std::endl;
    httplib::Client cli(server_addr);
    cli.set_connection_timeout(2, 0);
    cli.set_read_timeout(5, 0);

    bool need_warmup = false;
    for (int i = 1; i <= 5; ++i) {
        if (!key_exists(cli, "key_" + std::to_string(i))) {
            need_warmup = true;
            break;
        }
    }

    if (!need_warmup) {
        std::cout << "Popular keys exist. Skipping warm-up.\n";
        return;
    }

    for (int i = 1; i <= POPULAR_KEY_RANGE; ++i) {
        std::string key = "key_" + std::to_string(i);
        std::string value = "val_" + std::to_string(i);
        httplib::Params params{{"key", key}, {"value", value}};
        auto res = cli.Post("/create", params);
        if (!res || res->status != 200) std::cerr << "Warm-up failed for " << key << "\n";
    }
    std::cout << "Warm-up done.\n";
}

// ---------------------------------------------------------------------------
// Worker Thread
// ---------------------------------------------------------------------------
void client_thread(int thread_id, std::string server_addr, std::string workload_type) {
    long long local_successful_requests = 0;
    long long local_failed_requests = 0;
    double local_total_response_time_ms = 0.0;
    long long request_counter = 0;

    httplib::Client cli(server_addr);
    cli.set_connection_timeout(2, 0);
    cli.set_read_timeout(5, 0);

    std::mt19937 rng(std::random_device{}() + thread_id);
    std::uniform_int_distribution<> popular_key_dist(1, POPULAR_KEY_RANGE);
    std::uniform_int_distribution<> mix_dist(1, 100);

    while (!g_time_to_stop) {
        std::string key, value;
        httplib::Result res;
        request_counter++;

        auto start_time = std::chrono::high_resolution_clock::now();

        try {
            if (workload_type == "get_popular") {
                key = "key_" + std::to_string(popular_key_dist(rng));
                res = cli.Get("/read?key=" + key);

            } else if (workload_type == "get_all") {
                key = "get_all_" + std::to_string(thread_id) + "_" + std::to_string(request_counter);
                res = cli.Get("/read?key=" + key);

            } else if (workload_type == "put_all") {
                key = "put_all_" + std::to_string(thread_id) + "_" + std::to_string(request_counter);
                if (mix_dist(rng) <= PUT_DELETE_PERCENT) {
                    res = cli.Delete("/delete?key=" + key);
                } else {
                    value = generate_random_string(rng, 64);
                    httplib::Params params{{"key", key}, {"value", value}};
                    res = cli.Post("/create", params);
                }

            } else {  // get_put_mix
                if (mix_dist(rng) <= MIX_GET_PERCENT) {
                    key = "key_" + std::to_string(popular_key_dist(rng));
                    res = cli.Get("/read?key=" + key);
                } else {
                    key = "mix_put_" + std::to_string(thread_id) + "_" + std::to_string(request_counter);
                    value = generate_random_string(rng, 64);
                    httplib::Params params{{"key", key}, {"value", value}};
                    res = cli.Post("/create", params);
                }
            }

        } catch (...) {
            local_failed_requests++;
            continue;
        }

        auto end_time = std::chrono::high_resolution_clock::now();

        if (res && (res->status == 200 || res->status == 404)) {
            local_successful_requests++;
            std::chrono::duration<double, std::milli> elapsed = end_time - start_time;
            local_total_response_time_ms += elapsed.count();
        } else {
            local_failed_requests++;
        }
    }

    g_successful_requests += local_successful_requests;
    g_failed_requests += local_failed_requests;

    std::lock_guard<std::mutex> lock(g_metrics_mutex);
    g_total_response_time_ms += local_total_response_time_ms;
}

// ---------------------------------------------------------------------------
// Usage
// ---------------------------------------------------------------------------
void print_usage() {
    std::cerr << "Usage: ./load_generator <server_addr> <num_threads> <duration_sec> <workload_type>\n"
              << "Workloads:\n"
              << "  get_popular\n"
              << "  get_all\n"
              << "  put_all\n"
              << "  get_put_mix\n";
}

// ---------------------------------------------------------------------------
// MAIN
// ---------------------------------------------------------------------------
int main(int argc, char* argv[]) {
    if (argc != 5) {
        print_usage();
        return 1;
    }

    std::string server_addr = argv[1];
    int num_threads = std::stoi(argv[2]);
    int duration_sec = std::stoi(argv[3]);
    std::string workload_type = argv[4];

    std::cout << "--- CS744 Load Generator ---\n"
              << "Target Server:   " << server_addr << "\n"
              << "Load Level:      " << num_threads << " threads\n"
              << "Test Duration:   " << duration_sec << " seconds\n"
              << "Workload:        " << workload_type << "\n"
              << "-----------------------------\n";

    // Auto-warm-up for get_popular
    if (workload_type == "get_popular") {
        warm_up_popular_keys(server_addr);
    }

    CpuSnapshot cpu_before = read_cpu_snapshot();

    std::cout << "Starting load test..." << std::endl;

    std::vector<std::thread> threads;
    for (int i = 0; i < num_threads; ++i)
        threads.emplace_back(client_thread, i, server_addr, workload_type);

    std::this_thread::sleep_for(std::chrono::seconds(duration_sec));

    g_time_to_stop = true;
    std::cout << "\nStopping threads..." << std::endl;
    for (auto& t : threads) t.join();

    CpuSnapshot cpu_after = read_cpu_snapshot();
    double cpu_util = calculate_cpu_usage(cpu_before, cpu_after);

    double avg_throughput = g_successful_requests.load() / (double)duration_sec;
    double avg_response_time = (g_successful_requests.load() == 0)
                                   ? 0.0
                                   : g_total_response_time_ms / g_successful_requests.load();

    std::cout << "\n--- Load Test Results ---\n"
              << "Successful Requests: " << g_successful_requests.load() << "\n"
              << "Failed Requests:     " << g_failed_requests.load() << "\n"
              << "Throughput:          " << avg_throughput << " req/sec\n"
              << "Average Response Time: " << avg_response_time << " ms\n"
              << "CPU Utilization (system-wide): " << cpu_util << " %\n"
              << "---------------------------\n";

    return 0;
}
