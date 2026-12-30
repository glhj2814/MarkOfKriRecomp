#pragma once
#include <string>
class PS2Runtime;
// Loads mok_game.dll from the folder of the exe and registers its functions. false: message says what to tell the player.
bool mokLoadGameModule(PS2Runtime &runtime, std::string &message);
