// The game preparation on the console (prep/, tlou_prep.h): from the raw dump to what the runtime
// starts from (boot-linked.bin, content.bin, patches.bin, red-zone.bin, boot.json), in
// LocalState\prepared, on a background thread. No PC and no Python: the Spider launcher's way.
#pragma once
#include "pch.h"

namespace tlou {

class Preparer {
public:
    struct Status {
        bool running = false, finished = false, ok = false;
        std::string step;                 // the last line of the preparation's log
        std::string error;
        double seconds = 0;
    };

    // `root` holds CUSA00552 (and CUSA00552-patch); the result goes to `out`.
    void Start(const std::filesystem::path& root, const std::filesystem::path& out,
               std::function<void(const std::string&)> log);
    Status Snapshot() const;
    ~Preparer();

    // The source the folder `out` was prepared from (empty: not prepared, or files changed).
    static std::string Fingerprint(const std::filesystem::path& root);
    static bool UpToDate(const std::filesystem::path& root, const std::filesystem::path& out);

private:
    mutable std::mutex mutex_;
    Status status_;
    std::thread thread_;
};

} // namespace tlou
