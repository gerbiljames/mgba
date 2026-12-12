/* This Source Code Form is subject to the terms of the Mozilla Public
 * License, v. 2.0. If a copy of the MPL was not distributed with this
 * file, You can obtain one at http://mozilla.org/MPL/2.0/. */
#ifndef M_BHC_SERVER_H
#define M_BHC_SERVER_H

#include <mgba-util/common.h>

CXX_GUARD_START

// Serves Archipelago's BizHawk Client protocol. Networking and JSON run on a
// worker thread; memory requests run between frames on the emulation thread.

struct mCore;
struct mBHCServer;

struct mBHCServer* mBHCServerCreate(struct mCore* core);
void mBHCServerDestroy(struct mBHCServer* server);

CXX_GUARD_END

#endif
