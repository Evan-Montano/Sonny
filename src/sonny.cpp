// sonny.cpp
// Main entry point for the sonny project.

#include "common/logger.hpp"
#include "ui/ui.hpp"

int main() {
    Logger::Start();
    // Blocks until the user chooses Exit; every operation is started from the menu.
    UI::Get().RenderMenu();
    Logger::Stop();
    return 0;
}
