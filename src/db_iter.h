// DBIter: turns the raw stream of internal entries into what a user expects.
//
// The merged internal stream contains, for each user key, every version that
// still exists (newest first), including deletion markers, and possibly
// writes made after the iterator was created. DBIter shows:
//   * only entries with sequence number <= the snapshot (taken at creation),
//   * only the newest of those per user key,
//   * nothing for keys whose newest visible entry is a deletion.
#pragma once

#include <memory>

#include "internal_key.h"
#include "iterator.h"
#include "stratakv/db.h"

namespace stratakv {

std::unique_ptr<Iterator> NewDBIterator(std::unique_ptr<InternalIterator> internal,
                                        SequenceNumber snapshot);

}  // namespace stratakv
