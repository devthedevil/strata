#pragma once
#include "../cell/cell.h"
#include "transport.h"

namespace strata {

// Builds the request dispatcher for a cell. Factored out of the daemon so that
// the cluster tests run the same handler in process, against the same protocol
// codec, rather than a simplified stand-in that could drift from production.
RequestHandler MakeCellHandler(Cell* cell);

}  // namespace strata
