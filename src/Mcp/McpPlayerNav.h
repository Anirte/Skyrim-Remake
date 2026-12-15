#pragma once

#include <string>
#include <vector>

namespace McpNav
{
	// Installs PlayerCharacter::Update and PlayerControls::ProcessEvent vfunc hooks.
	void InstallHooks();

	// Cancels any active navmesh movement and zeroes movement inputs.
	void Cancel();

	// True while the player is actively navigating along a navmesh path.
	bool IsActive();

	// Appends navActive/navState/navDistRemaining/navWaypoint lines to status.txt.
	void AppendStatusLines(std::vector<std::string>& a_outLines);

	// Handles nav_move_to, nav_stop, nav_status bridge commands.
	bool HandleNavCommand(const std::string& a_name,
		const std::vector<std::string>& a_args,
		bool& a_outOk,
		std::vector<std::string>& a_outLines);
}
