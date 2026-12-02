// ui.hpp
// Terminal UI singleton (Meyers' singleton): the menus, the console pane, and the temporary
// views that long-running operations show while they work on their own threads.

#pragma once

#include "../common/logger.hpp"
#include "../core/setup.hpp"
#include "../runtime/runtime.hpp"
#include "ftxui/dom/elements.hpp"

#include <ftxui/dom/direction.hpp>
#include <ftxui/ftxui.hpp>
#include <format>
#include <mutex>
#include <thread>

using namespace ftxui;

/**
 * @brief Owns the terminal menus and synchronizes temporary operation views.
 */
class UI {
private:
    // MEMBERS

    /**
     * @brief Tab positions in the Container::Tab built by RenderMenu. CurrentMenu holds one of them.
     */
    static constexpr int MAIN_MENU = 0;
    static constexpr int SANDBOX_MENU = 1;
    static constexpr int SETUP_MENU = 2;
    static constexpr int TEMPORARY_VIEW = 3;

    /**
     * @brief Rows of the clear-log confirmation dialog; ClearLogConfirmationSelected holds one of them.
     */
    static constexpr int CLEAR_LOG_CONFIRM_OPTION = 0;
    static constexpr int CLEAR_LOG_CANCEL_OPTION = 1;

    /** @brief Terminal rows reserved for the console pane below the menus. */
    static constexpr int CONSOLE_HEIGHT_ROWS = 12;

    App Screen = ScreenInteractive::Fullscreen();

    /**
     * @brief Visible tab (MAIN_MENU, SANDBOX_MENU, SETUP_MENU, or TEMPORARY_VIEW).
     */
    int CurrentMenu = MAIN_MENU;

    /**
     * @brief Highlighted entry in each menu; an index into the matching *Entries vector.
     */
    int MainSelected = 0;
    int SandboxSelected = 0;
    int SetupSelected = 0;

    /** @brief Whether the setup menu is replaced by the clear-log confirmation dialog. */
    bool ClearLogConfirmationVisible = false;

    /** @brief Highlighted dialog row; reset to Cancel each time the dialog opens. */
    int ClearLogConfirmationSelected = CLEAR_LOG_CANCEL_OPTION;

    /** @brief Result of the last clear-log attempt, shown under the setup menu. */
    std::string ClearLogStatus;

    // Menu labels. Their order must match the case labels in RenderMenu's on_enter handlers.
    std::vector<std::string> MainEntries = {
        "Sandbox",
        "Setup",
        "Exit"
    };

    std::vector<std::string> SandboxEntries = {
        "Live Runtime (Webull sandbox)",
        "Offline Runtime",
        "Back"
    };

    std::vector<std::string> SetupEntries = {
        "Run All Setup Processes (Clears Everything)",
        "Download Historical Records (Clears Existing)",
        "Download Missing Records (Keeps Existing)",
        "Update Indexes",
        "Clear Log File",
        "Back"
    };

    MenuOption MainMenuOptions;
    MenuOption SandboxMenuOptions;
    MenuOption SetupMenuOptions;

    using RenderFunction = std::function<ftxui::Element()>;

    /** @brief Draws the active temporary view; empty when none is shown. */
    RenderFunction TemporaryRenderer;

    /** @brief Interactive temporary view that receives key events first; null for render-only views. */
    ftxui::Component TemporaryComponent;

    /** @brief Tab to return to when the temporary view's ViewGuard is destroyed. */
    int TemporaryPreviousMenu = MAIN_MENU;

    /**
     * @brief Guards all view state shared between the UI thread and operation threads.
     * The UI thread holds it while rendering and handling events. Operation threads take it
     * through PushView, RestorePreviousMenu, and Update. Recursive so UI-thread callbacks
     * can call these methods while the UI thread already holds it.
     */
    std::recursive_mutex ViewMutex;

    /**
     * @brief Root component that holds the view lock while the UI thread renders or handles events,
     * so it never observes view state that an operation thread is halfway through changing.
     */
    class LockedRoot : public ComponentBase {
    public:
        // CONSTRUCTOR

        LockedRoot(Component child, std::recursive_mutex &mutex)
            : Mutex(mutex) {
            Add(std::move(child));
        }

        // METHODS

        Element OnRender() override {
            std::lock_guard lock(this->Mutex);
            return ChildAt(0)->Render();
        }

        bool OnEvent(Event event) override {
            std::lock_guard lock(this->Mutex);
            // Forward directly: the child is not focusable while a temporary view is shown.
            return ChildAt(0)->OnEvent(event);
        }

    private:
        // MEMBERS

        std::recursive_mutex &Mutex;
    };

    // CONSTRUCTOR
    UI() = default;
    UI(const UI&) = delete;
    UI(UI&&) = delete;

    // OPERATORS
    UI &operator=(const UI&) = delete;
    UI &operator=(UI&&) = delete;

    // METHODS

    /**
     * @brief Removes the temporary view and returns to the tab that was visible before it.
     * Called by ViewGuard when an operation is finished with its view.
     */
    void RestorePreviousMenu() {
        {
            // Cleared synchronously so the renderer cannot run after the caller's captured state is destroyed.
            std::lock_guard lock(this->ViewMutex);
            this->TemporaryRenderer = nullptr;
            this->TemporaryComponent.reset();
            this->CurrentMenu = this->TemporaryPreviousMenu;
        }
        this->Screen.PostEvent(Event::Custom);
    }

    /**
     * @brief Runs a menu operation on a detached thread so the UI stays responsive.
     * Exceptions are logged instead of terminating the application.
     *
     * @param callback Operation to run.
     */
    void DispatchOperation(std::function<void()> callback) {
        std::thread([cb = std::move(callback)] {
            // An exception escaping a detached thread terminates the whole application.
            try {
                cb();
            }
            catch (const std::exception &error) {
                Logger::Error(std::format("Operation failed: {}", error.what()), true);
            }
            catch (...) {
                Logger::Error("Operation failed with an unknown error.", true);
            }
        }).detach();
    }

public:
    // MEMBERS

    /**
     * @brief Restores the previous UI menu when a temporary view leaves scope.
     */
    class ViewGuard {
    private:
        // MEMBERS
        UI *Ui;

    public:
        // CONSTRUCTOR
        explicit ViewGuard(UI *ui)
            : Ui(ui) {}

        ViewGuard(const ViewGuard&) = delete;
        ViewGuard &operator=(const ViewGuard&) = delete;

        ViewGuard(ViewGuard &&other) noexcept
            : Ui(other.Ui) {
                other.Ui = nullptr;
            }

        // DESTRUCTOR

        ~ViewGuard() {
            if (Ui) {
                Ui->RestorePreviousMenu();
            }
        }

        // OPERATORS

        ViewGuard &operator=(ViewGuard &&other) noexcept {
            if (this != &other) {
                if (Ui) {
                    Ui->RestorePreviousMenu();
                }

                Ui = other.Ui;
                other.Ui = nullptr;
            }

            return *this;
        }
    };

    // METHODS

    /** @brief Returns the single UI instance. */
    static UI &Get() {
        static UI instance;
        return instance;
    }

    /** @brief Draws the cat logo: a 5x4 pixel sprite that occupies five columns and two terminal rows. */
    Element OrangeTabbyIcon() {
        static constexpr int SPRITE_WIDTH = 5;
        static constexpr int SPRITE_HEIGHT = 4;

        // Each digit indexes the palette below.
        static constexpr const char* pixels[] = {
            "10001",
            "13231",
            "15151",
            "04340",
        };

        static const Color palette[] = {
            Color::Default,           // 0: transparent
            Color::RGB(255, 148, 40), // 1: orange fur
            Color::RGB(177, 70, 20),  // 2: tabby stripes
            Color::RGB(246, 137, 142),// 3: ears and nose
            Color::RGB(255, 220, 166),// 4: cream muzzle
            Color::RGB(65, 35, 22),   // 5: eyes and mouth
        };

        // One terminal cell shows two stacked pixels with half blocks.
        Elements rows;
        for (int y = 0; y < SPRITE_HEIGHT; y += 2) {
            Elements row;
            for (int x = 0; x < SPRITE_WIDTH; ++x) {
                const int top = pixels[y][x] - '0';
                const int bottom = pixels[y + 1][x] - '0';

                if (top == 0 && bottom == 0) {
                    row.push_back(text(" "));
                } else if (top == 0) {
                    row.push_back(text("▄") | color(palette[bottom]));
                } else if (bottom == 0) {
                    row.push_back(text("▀") | color(palette[top]));
                } else {
                    row.push_back(text("▀") | color(palette[top])
                                            | bgcolor(palette[bottom]));
                }
            }
            rows.push_back(hbox(std::move(row)));
        }
        return vbox(std::move(rows));
    }

    /** @brief Draws the "SONNY" wordmark: four pixel rows rendered in two terminal rows using half blocks. */
    Element SonnyTitle() {
        return vbox({
            text("▄█▀▀ ▄▀▀▄ █▄ █ █▄ █ ▀▄▄▀"),
            text("▄▄█▀ ▀▄▄▀ █ ▀█ █ ▀█  ██ ")
        });
    }

    /**
     * @brief Builds the menus and runs the UI loop on the calling thread until the user chooses Exit.
     */
    void RenderMenu() {
        this->MainMenuOptions.on_enter = [&] {
            switch (this->MainSelected) {
                case 0:
                    // Sandbox
                    this->CurrentMenu = SANDBOX_MENU;
                    break;
                case 1:
                    // Setup
                    this->CurrentMenu = SETUP_MENU;
                    break;

                case 2:
                    // Exit
                    this->Screen.ExitLoopClosure()();
                    break;

                default:
                    break;
            }
        };

        auto mainMenu =
        Menu(
            &this->MainEntries,
            &this->MainSelected,
            this->MainMenuOptions
        );

        this->SandboxMenuOptions.on_enter = [&] {
            switch(this->SandboxSelected) {
                case 0:
                    // Start sandbox spy quote stream.
                    DispatchOperation(&Runtime::BeginSandboxRuntime);
                    break;
                case 1:
                    // Offline runtime
                    DispatchOperation(&Runtime::BeginOfflineRuntime);
                    break;
                case 2:
                    // Back to main menu
                    this->CurrentMenu = MAIN_MENU;
                    break;
                default:
                    break;
            }
        };

        auto sandboxMenu =
        Menu(
            &this->SandboxEntries,
            &this->SandboxSelected,
            this->SandboxMenuOptions
        );

        this->SetupMenuOptions.on_enter = [&] {
            switch (this->SetupSelected) {
                case 0:
                    // Total setup process
                    DispatchOperation(&Core::Setup::ExecuteTotalSetupProcess);
                    break;

                case 1:
                    // Download all record files
                    DispatchOperation(&Core::Setup::ExecuteDownloadAllRecordFiles);
                    break;

                case 2:
                    // Download missing records, keep existing
                    DispatchOperation(&Core::Setup::ExecuteDownloadAllMissingRecordFiles);
                    break;

                case 3:
                    // Update indexes
                    DispatchOperation(&Core::Setup::ExecuteUpdateIndexes);
                    break;

                case 4:
                    // Clear log file: ask for confirmation first, defaulting to Cancel.
                    this->ClearLogConfirmationSelected = CLEAR_LOG_CANCEL_OPTION;
                    this->ClearLogStatus.clear();
                    this->ClearLogConfirmationVisible = true;
                    break;

                case 5:
                    // Back to main menu
                    this->CurrentMenu = MAIN_MENU;
                    break;

                default:
                    break;
            }
        };

        auto setupMenu =
        Menu(
            &this->SetupEntries,
            &this->SetupSelected,
            this->SetupMenuOptions
        );

        // Temporary view
        auto temporaryView = Renderer([&] {
            if (this->TemporaryRenderer) {
                return this->TemporaryRenderer();
            }

            return text("No temporary view.");
        });

        // Menu container; the order must match MAIN_MENU, SANDBOX_MENU, SETUP_MENU, TEMPORARY_VIEW.
        auto menus = Container::Tab(
            {
                mainMenu,
                sandboxMenu,
                setupMenu,
                temporaryView
            },
            &this->CurrentMenu
        );

        // Console window
        auto consoleView = Renderer([&] {
            const auto messages = Logger::GetConsoleMessages();

            Elements lines;

            for (const auto& message : messages) {
                lines.push_back(text(message));
            }

            if (lines.empty()) {
                lines.push_back(text("Console is empty."));
            }

            return window(
                text("Console") | bold,
                vbox(std::move(lines))
            );
        });

        // UI
        auto renderer = Renderer(menus, [&] {
            Element mainView;

            if (this->CurrentMenu == TEMPORARY_VIEW) {
                mainView = temporaryView->Render();
            }
            else if (this->CurrentMenu == SETUP_MENU && this->ClearLogConfirmationVisible) {
                mainView = window(
                    text("Clear Current Log File?") | bold,
                    vbox({
                        text("This will erase today's Sonny log file."),
                        text("The action cannot be undone."),
                        text(this->ClearLogConfirmationSelected == CLEAR_LOG_CONFIRM_OPTION
                            ? "> Clear log file"
                            : "  Clear log file"),
                        text(this->ClearLogConfirmationSelected == CLEAR_LOG_CANCEL_OPTION
                            ? "> Cancel"
                            : "  Cancel"),
                        text("Use Up/Down to choose, Enter to confirm, Esc to cancel.")
                    })
                ) | center;
            }
            else {
                std::string title;
                switch (this->CurrentMenu) {
                    case MAIN_MENU: title = "Menu"; break;
                    case SANDBOX_MENU: title = "Sandbox"; break;
                    case SETUP_MENU: title = "Setup"; break;
                    default: title = "Sonny"; break;
                }
                Elements menuContent{menus->Render()};
                if (this->CurrentMenu == SETUP_MENU && this->ClearLogStatus.empty() == false) {
                    menuContent.push_back(text(this->ClearLogStatus));
                }
                mainView = window(text(title) | bold, vbox(std::move(menuContent)));
            }

            // Application title and icon
            auto titleBox = hbox({
                OrangeTabbyIcon(),
                text("  "), // Horizontal spacing
                SonnyTitle()
            }) | center | size(HEIGHT, EQUAL, 2); // Both logo parts are two terminal rows tall.

            return vbox({
                titleBox,
                mainView | flex,
                consoleView->Render()
                    | size(HEIGHT, EQUAL, CONSOLE_HEIGHT_ROWS)
            }) | flex;
        });

        // Global keyboard handling
        auto app = CatchEvent(renderer, [&](Event event) {
            // The confirmation dialog is modal: it consumes every event while visible.
            if (this->CurrentMenu == SETUP_MENU && this->ClearLogConfirmationVisible) {
                if (event == Event::Escape) {
                    this->ClearLogConfirmationVisible = false;
                } else if (event == Event::ArrowUp || event == Event::ArrowDown) {
                    this->ClearLogConfirmationSelected =
                        1 - this->ClearLogConfirmationSelected;
                } else if (event == Event::Return) {
                    if (this->ClearLogConfirmationSelected == CLEAR_LOG_CONFIRM_OPTION) {
                        this->ClearLogStatus = Logger::ClearCurrentLogFile()
                            ? "Today's log file was cleared."
                            : "Could not clear today's log file.";
                    }
                    this->ClearLogConfirmationVisible = false;
                }
                return true;
            }

            // Forward events to the active temporary component first.
            if (this->CurrentMenu == TEMPORARY_VIEW && this->TemporaryComponent) {
                if (this->TemporaryComponent->OnEvent(event)) {
                    return true;
                }
            }

            if (event == Event::Escape) {
                switch (this->CurrentMenu) {
                    case SANDBOX_MENU:
                    case SETUP_MENU:
                        this->CurrentMenu = MAIN_MENU;
                        return true;

                    default:
                        break;
                }
            }

            return false;
        });

        // Run
        this->Screen.Loop(Make<LockedRoot>(app, this->ViewMutex));
    }

    /**
     * @brief Show a temporary view until the returned guard is destroyed.
     * The renderer runs on the UI thread, so any state it reads must be changed through Update.
     *
     * @param renderer Draws the view. Anything it captures must outlive the returned guard.
     * @return Guard that restores the previous menu when destroyed.
     */
    ViewGuard PushView(RenderFunction renderer) {
        {
            std::lock_guard lock(this->ViewMutex);
            this->TemporaryComponent.reset();
            this->TemporaryPreviousMenu = this->CurrentMenu;
            this->TemporaryRenderer = std::move(renderer);
            this->CurrentMenu = TEMPORARY_VIEW;
        }
        this->Screen.PostEvent(Event::Custom);

        return ViewGuard(this);
    }

    /**
     * @brief Show a temporary interactive view until the returned guard is destroyed.
     * The component receives key events before the global handlers.
     *
     * @param component View to render and forward events to.
     * @return Guard that restores the previous menu when destroyed.
     */
    ViewGuard PushView(ftxui::Component component) {
        {
            std::lock_guard lock(this->ViewMutex);
            this->TemporaryPreviousMenu = this->CurrentMenu;

            // Retain the component so its event handler remains accessible.
            this->TemporaryComponent = component;

            // Also provide its rendering function to the existing view system.
            this->TemporaryRenderer = [component = std::move(component)] {
                return component->Render();
            };

            this->CurrentMenu = TEMPORARY_VIEW;
        }
        this->Screen.PostEvent(Event::Custom);

        return ViewGuard(this);
    }

    /** @brief Asks the UI thread to redraw. Safe to call from any thread. */
    void Refresh() {
        this->Screen.PostEvent(Event::Custom);
    }

    /**
     * @brief Change state read by a temporary view's renderer, then redraw.
     * Operation threads must use this instead of writing that state directly.
     *
     * @param mutation Changes to apply while the view lock is held. Keep it short.
     */
    void Update(const std::function<void()> &mutation) {
        {
            std::lock_guard lock(this->ViewMutex);
            mutation();
        }
        this->Refresh();
    }

};
