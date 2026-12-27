#include <iostream>
#include <vector>
#include <string>
#include <map>
#include <memory>
#include <unordered_map>
#include <mutex>
#include <cstddef>
#include <chrono>
#include <set>
#include <thread>

#include "recording.h"
#include "../xdfwriter/xdfwriter.h"
#include <lsl_cpp.h>

// Global registry of active recordings, keyed by their raw pointer.
// The raw pointer is the opaque handle returned to Node.js
// The unique_ptr owns the lifetime on the C++ side.
static std::unordered_map<recording*, std::unique_ptr<recording>> g_recordings;
static std::mutex g_recordings_mutex;

// How long to look for streams that are already online, in seconds.
static const double online_resolve_wait = 0.5;
// How long the recorder gets to subscribe to the streams that are already online.
static const auto subscribe_wait = std::chrono::milliseconds(500);
// Longer than the recorder's chunk_interval, so it pulls once more before it stops.
static const auto last_pull_wait = chunk_interval + std::chrono::milliseconds(250);

static bool matches_any(const lsl::stream_info& stream, const std::vector<std::string>& queries) {
    for (const auto& query : queries) {
        if (stream.matches_query(query.c_str())) return true;
    }
    return false;
}

static std::vector<lsl::stream_info> resolve_online_streams(const std::vector<std::string>& queries) {
    std::vector<lsl::stream_info> matches;
    std::set<std::string> source_ids;

    for (const auto& stream : lsl::resolve_streams(online_resolve_wait)) {
        const std::string source_id = stream.source_id();
        // like the recorder's own watchlist, skip streams whose source id is empty or already known
        if (!source_id.empty() && matches_any(stream, queries) && source_ids.insert(source_id).second) {
            matches.push_back(stream);
        }
    }
    return matches;
}

static std::vector<std::string> excluding_streams(const std::vector<std::string>& queries,
                                                  const std::vector<lsl::stream_info>& streams) {
    std::string exclusions;
    for (const auto& stream : streams) {
        exclusions += " and not(source_id=\"" + stream.source_id() + "\")";
    }

    std::vector<std::string> result;
    for (const auto& query : queries) {
        result.push_back("(" + query + ")" + exclusions);
    }
    return result;
}

extern "C" {

    // Create a new recording.
    //
    // filename        path to the .xdf file
    // watchfor        null-terminated array of const char* predicates; last element must be nullptr
    // watchfor_count  number of entries in watchfor array
    // info_keys       array of header keys, written as <key>value</key> in the file header's <info>
    // info_values     array of header values, escaped as XML text
    // info_count      number of entries in info_keys and info_values
    //
    // Blocks for about a second while the streams that are already online are found and subscribed
    // to, so that the samples pushed after this returns are recorded.
    //
    // Returns: opaque recording* handle, or nullptr on failure.
    recording* recording_create(const char* filename, 
                                const char** watchfor, 
                                std::size_t watchfor_count,
                                const char** info_keys,
                                const char** info_values,
                                std::size_t info_count) {
        if (!filename || !*filename) {
            std::cerr << "[recording_create] Invalid filename.\n";
            return nullptr;
        }

        std::vector<std::string> watchfor_vec;
        
        if (watchfor && watchfor_count > 0) {
            watchfor_vec.reserve(watchfor_count);
            for (std::size_t i = 0; i < watchfor_count; ++i) {
                const char* s = watchfor[i];
                if (!s) {
                    std::cerr << "[recording_create] Null watchfor entry at index "
                            << i << "\n";
                    return nullptr;
                }
                watchfor_vec.emplace_back(s);
            }
        }

        info_entries_t info;

        if (info_count > 0) {
            if (!info_keys || !info_values) {
                std::cerr << "[recording_create] Missing info keys or values.\n";
                return nullptr;
            }

            info.reserve(info_count);
            for (std::size_t i = 0; i < info_count; ++i) {
                if (!info_keys[i] || !info_values[i]) {
                    std::cerr << "[recording_create] Null info entry at index "
                            << i << "\n";
                    return nullptr;
                }
                info.emplace_back(info_keys[i], info_values[i]);
            }
        }

        std::map<std::string, int> sync_options; // currently empty; fill as needed

        std::unique_ptr<recording> rec;
        try {
            const auto online_streams = resolve_online_streams(watchfor_vec);

            rec = std::make_unique<recording>(
                std::string(filename),
                online_streams,
                excluding_streams(watchfor_vec, online_streams),
                sync_options,
                true,  // collect_offsets
                info
            );
        } catch (const std::exception& ex) {
            std::cerr << "[recording_create] Exception constructing recording: "
                      << ex.what() << "\n";
            return nullptr;
        } catch (...) {
            std::cerr << "[recording_create] Unknown exception constructing recording.\n";
            return nullptr;
        }

        std::this_thread::sleep_for(subscribe_wait);

        recording* handle = rec.get();

        {
            std::lock_guard<std::mutex> lock(g_recordings_mutex);
            auto [it, inserted] = g_recordings.emplace(handle, std::move(rec));
            if (!inserted) {
                std::cerr << "[recording_create] Failed to insert recording into registry.\n";
                return nullptr;
            }
        }

        std::cout << "Recording created and registered.\n";
        return handle;
    }

    // Request a graceful stop of the recording.
    // The recording implementation should observe the shutdown flag and let
    // its internal threads exit, then flush and close in its destructor.
    // Blocks for last_pull_wait first, so that the samples pushed before this are recorded.
    void recording_stop(recording* instance) {
        if (!instance) {
            std::cerr << "[recording_stop] Null instance.\n";
            return;
        }

        std::this_thread::sleep_for(last_pull_wait);

        std::lock_guard<std::mutex> lock(g_recordings_mutex);
        auto it = g_recordings.find(instance);
        if (it == g_recordings.end()) {
            std::cerr << "[recording_stop] Instance not found in registry.\n";
            return;
        }

        try {
            it->second->requestStop();
        } catch (const std::exception& ex) {
            std::cerr << "[recording_stop] Exception in requestStop(): "
                      << ex.what() << "\n";
        } catch (...) {
            std::cerr << "[recording_stop] Unknown exception in requestStop().\n";
        }

        std::cout << "Recording stopped.\n";
    }

    // Destroy a recording instance.
    // This removes it from the registry and lets the unique_ptr run the destructor.
    // The destructor is where you should join threads and close the XDF file.
    void recording_delete(recording* instance) {
        if (!instance) {
            std::cerr << "[recording_delete] Null instance.\n";
            return;
        }

        std::unique_ptr<recording> owned;

        {
            std::lock_guard<std::mutex> lock(g_recordings_mutex);
            auto it = g_recordings.find(instance);
            if (it == g_recordings.end()) {
                std::cerr << "[recording_delete] Instance not found in registry.\n";
                return;
            }
            owned = std::move(it->second);
            g_recordings.erase(it);
        }

        // owned goes out of scope here; ~recording() runs.
        // That should stop the recording, join any threads, and close the file.
        std::cout << "Recording destroyed.\n";
    }
}