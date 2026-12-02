// dukascopy.hpp
// Procedure responsible for exporting historical raw tick data into a binary
// format used by Sonny's ML architecture.

#pragma once

namespace Dukascopy {
    /**
     * @brief Exports every weekday from Core::Setup::BEGIN_DATE through END_DATE into
     * storage/corpus/<date>.corpus and storage/records/<date>.rec.
     *
     * Blocks until the run finishes and shows a progress view through UI::Get(), so call it
     * from an operation thread. Days that fail are recorded in storage/records/failed_downloads.json.
     *
     * @param replaceExisting When true, re-download every weekday, including days that are already
     *        complete on disk and days that failed before. When false, keep validated complete days
     *        and skip days recorded as failed.
     * @throws std::exception If the failed-download tracking file cannot be saved; the run stops.
     */
    void BeginCorpusExport(bool replaceExisting = false);
}
