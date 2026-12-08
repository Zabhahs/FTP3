#pragma once
#include <3ds.h>

// Opens the listening socket. socInit() must already have succeeded.
bool ftpStart(FS_Archive sdmc);

// Drops every client and closes all sockets.
void ftpStop(void);

// Runs one non-blocking step of the server (accept, commands, transfers).
// Returns true if any data moved, i.e. it is worth calling again right away.
bool ftpPoll(void);

// True while at least one client is connected.
bool ftpHasClients(void);

// True while a listing or file transfer is in flight.
bool ftpTransferring(void);
