#pragma once

// Resource IDs shared by the .rc files and the code. Windows shows an exe's lowest-numbered icon as the exe's own.
#define kAppIcon		1	// the program's own icon: the cube with a lock (the broker), or with an agent (AgentLease)
#define kIconInUse		2	// tray: amber hourglass: an agent is using it
#define kIconFull		3	// tray: red X: not free for agents
#define kIconLow		4	// tray: red warning sign: not free for agents nor the owner
#define kIconFree		5	// tray: the cube with the green tick: free for agents
