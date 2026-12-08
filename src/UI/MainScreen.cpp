#include "./MainScreen.hpp"

#include "./NavigationSidebar.hpp"
#include "Common/CoroutineExecutor.hpp"
#include "Common/Types.hpp"
#include "Components/StatusBar.hpp"
#include "Grpc/HealthChecker.hpp"
#include "State/Actions.hpp"
#include "State/AppState.hpp"
#include "State/Reducer.hpp"
#include "UI/UIHelpers.hpp"
#include "Views/AuthModal.hpp"
#include "Views/CreateTaskView.hpp"
#include "Views/ProjectModal.hpp"
#include "Views/ReviewView.hpp"
#include "Views/TaskBoardView.hpp"

#include <chrono>
#include <ftxui/component/event.hpp>
#include <ftxui/dom/elements.hpp>
#include <ftxui/screen/terminal.hpp>
#include <optional>
#include <string>
#include <TaskStoreService.pb.h>
#include <utility>
#include <vector>

namespace Aquarium::UI {
namespace {
using namespace ftxui;
using State::Action;
using State::Reducer;
using State::ViewType;

class GlobalEventFilter : public ComponentBase {
private:
    std::function<void()> _onQuit;
    std::function<void()> _onProjectSwitch;
    std::function<void(ViewType)> _onNavigate;
    std::function<void()> _onEscape;

public:
    GlobalEventFilter(Component child,
                      std::function<void()> onQuit,
                      std::function<void()> onProjectSwitch,
                      std::function<void(ViewType)> onNavigate,
                      std::function<void()> onEscape)
        : _onQuit(std::move(onQuit)),
          _onProjectSwitch(std::move(onProjectSwitch)),
          _onNavigate(std::move(onNavigate)), _onEscape(std::move(onEscape)) {
        Add(std::move(child));
    }

    bool OnEvent(Event event) override {
        if (event == Event::Character('\x03')) {
            _onQuit();
            return true;
        }
        if (event == Event::Character('\x10')) {
            _onProjectSwitch();
            return true;
        }

        if (ComponentBase::OnEvent(event)) {
            return true;
        }

        if (event == Event::Character('q')) {
            _onQuit();
            return true;
        }
        if (event == Event::Character('1')) {
            _onNavigate(ViewType::Tasks);
            return true;
        }
        if (event == Event::Character('2')) {
            _onNavigate(ViewType::Review);
            return true;
        }
        if (event == Event::Character('3')) {
            _onNavigate(ViewType::CreateTask);
            return true;
        }
        if (event == Event::Escape) {
            _onEscape();
            return true;
        }
        return false;
    }
};

} // namespace

MainScreen::MainScreen(Config::ConfigManager& configManager)
    : _configManager(configManager),
      _backendClient(configManager.GetActiveServer(),
                     configManager.GetActiveToken()),
      _screen(ScreenInteractive::Fullscreen()),
      _executor([this](decltype(_executor)::UiFunc fn) {
          _screen.Post(std::move(fn));
          _screen.PostEvent(Event::Custom);
      }),
      _healthChecker(_backendClient,
                     std::chrono::seconds(5),
                     [this](bool serving) {
                         const auto status =
                             serving ? State::ConnectionStatus::Connected
                                     : State::ConnectionStatus::Offline;
                         Dispatch(State::SetConnectionStatusAction{status});
                     }),
      _eventSubscriber(
          _backendClient,
          [this](const aquarium::api::TaskEvent& event) {
              HandleTaskEvent(event);
          },
          [this] { FetchInitialData(); }) {
    InitState();
}

MainScreen::~MainScreen() {
    _healthChecker.Stop();
    _eventSubscriber.Stop();
    _executor.Stop();
}

void MainScreen::InitState() {
    _state.session.serverHost = _configManager.GetActiveServer();
    _state.session.authToken = _configManager.GetActiveToken();
    auto session = _configManager.GetActiveSession();
    if (session) {
        _state.session.userId = session->userId;
        _state.session.userName = session->userName;
    }

    if (_state.session.IsAuthenticated()) {
        _state.connectionStatus = State::ConnectionStatus::Connecting;
    } else {
        _state.connectionStatus = State::ConnectionStatus::Offline;
        if (!_configManager.GetSavedProjects().empty()) {
            _state.session.serverHost.clear();
            _state.activeModal = State::ModalType::ProjectModal;
            _showProjectModal = true;
        } else {
            _state.activeModal = State::ModalType::AuthModal;
            _showAuthModal = true;
        }
    }
}

void MainScreen::HandleTaskEvent(const aquarium::api::TaskEvent& event) {
    using aquarium::api::TaskEvent;
    switch (event.type()) {
    case TaskEvent::TASK_CREATED:
        if (event.has_task()) {
            Dispatch(State::TaskCreatedAction{event.task()});
        }
        Dispatch(State::ShowToastAction{
            .message = "Task #" + std::to_string(event.taskid()) + " created",
            .severity = State::ToastSeverity::Info,
        });
        break;

    case TaskEvent::TASK_UPDATED:
    case TaskEvent::WORKER_ASSIGNED:
    case TaskEvent::WORKER_REMOVED:
        if (event.has_task()) {
            Dispatch(State::TaskUpdatedAction{event.task()});
        }
        Dispatch(State::ShowToastAction{
            .message = "Task #" + std::to_string(event.taskid()) + " updated",
            .severity = State::ToastSeverity::Info,
        });
        break;

    case TaskEvent::STATUS_CHANGED:
        if (event.has_task()) {
            Dispatch(State::TaskUpdatedAction{event.task()});
            std::string toastMsg = "Task #" + std::to_string(event.taskid());
            toastMsg += " moved to ";
            toastMsg += GetStatusBadge(event.task().status()).text;
            Dispatch(State::ShowToastAction{
                .message = std::move(toastMsg),
                .severity = State::ToastSeverity::Info,
            });
        }
        break;

    case TaskEvent::TASK_REJECTED:
        if (event.has_task()) {
            aquarium::api::Comment c = event.has_comment()
                                           ? event.comment()
                                           : aquarium::api::Comment{};
            Dispatch(State::TaskRejectedAction{
                .task = event.task(),
                .comment = c,
            });
        }
        Dispatch(State::ShowToastAction{
            .message = "Task #" + std::to_string(event.taskid()) +
                       " rejected for revision",
            .severity = State::ToastSeverity::Warning,
        });
        break;

    case TaskEvent::COMMENT_ADDED:
        if (event.has_comment()) {
            Dispatch(State::CommentAddedAction{event.comment()});
        }
        Dispatch(State::ShowToastAction{
            .message = "New remark on task #" + std::to_string(event.taskid()),
            .severity = State::ToastSeverity::Info,
        });
        break;

    case TaskEvent::TASK_DELETED:
        Dispatch(State::TaskDeletedAction{event.taskid()});
        Dispatch(State::ShowToastAction{
            .message = "Task #" + std::to_string(event.taskid()) + " deleted",
            .severity = State::ToastSeverity::Info,
        });
        break;

    default:
        break;
    }
}

void MainScreen::Dispatch(const Action& action) {
    _screen.Post([this, action] {
        _state = Reducer::Reduce(_state, action);
        _showAuthModal = (_state.activeModal == State::ModalType::AuthModal);
        _showProjectModal =
            (_state.activeModal == State::ModalType::ProjectModal);
        _activeTabIndex = static_cast<int>(_state.currentView);
    });
    _screen.PostEvent(Event::Custom);
}

const State::AppState& MainScreen::GetState() const noexcept {
    return _state;
}

ScreenInteractive& MainScreen::GetScreen() noexcept {
    return _screen;
}

Element MainScreen::RenderHeader() const {
    if (!_state.session.IsAuthenticated() &&
        _state.session.serverHost.empty()) {
        return hbox({
                   text(" Aquarium TUI ") | bold | color(Color::CyanLight),
                   text(" - No project selected (Ctrl+P to select)") | dim,
                   filler(),
               }) |
               border;
    }

    std::string userDisplay =
        _state.session.IsAuthenticated()
            ? _state.session.userName +
                  " [ID: " + std::to_string(_state.session.userId) + "]"
            : "Unauthenticated";

    return hbox({
               text(" Aquarium TUI ") | bold | color(Color::CyanLight),
               text(" - Connected: ") | dim,
               text(_state.session.serverHost) | bold,
               text(" (User: ") | dim,
               text(userDisplay) | color(Color::YellowLight) | bold,
               text(")") | dim,
               filler(),
           }) |
           border;
}

Common::DetachedTask MainScreen::FetchInitialData() {
    const auto generation = _sessionGeneration.load();

    co_await _executor.Background();
    if (_executor.IsStopped() || generation != _sessionGeneration.load()) {
        co_return;
    }

    auto usersRes = co_await _backendClient.GetAllUsers();
    if (_executor.IsStopped() || generation != _sessionGeneration.load()) {
        co_return;
    }
    usersRes.OnValue([this](const auto& value) {
        Dispatch(State::UsersLoadedAction{value});
    });

    auto tasksRes = _backendClient.GetTasks();
    if (generation != _sessionGeneration.load()) {
        co_return;
    }

    tasksRes.Match(
        [this, generation](aquarium::api::GetTasksResponse& response) {
            std::vector<aquarium::api::Task> tasksList(response.tasks().begin(),
                                                       response.tasks().end());

            Dispatch(State::TasksLoadedAction{tasksList});

            if (tasksList.empty()) {
                return;
            }

            auto firstId = tasksList.front().id();
            auto commentsRes = _backendClient.GetComments(firstId);

            if (generation != _sessionGeneration.load()) {
                return;
            }

            commentsRes.OnValue([this, &firstId](const auto& comments) {
                Dispatch(State::CommentsLoadedAction{
                    .taskId = firstId,
                    .comments = comments,
                });
            });
        },
        [this](const Common::AppError& error) {
            Dispatch(State::ShowToastAction{
                .message = "Failed to load tasks: " + error.message,
                .severity = State::ToastSeverity::Error,
            });
        });

    co_return;
}

void MainScreen::ExitToProjectSelector() {
    if (_state.activeModal == State::ModalType::ProjectModal &&
        !_state.session.IsAuthenticated()) {
        return;
    }

    ++_sessionGeneration;
    _projectModalError.clear();

    _healthChecker.Stop();
    _eventSubscriber.Stop();
    _backendClient.SetAuthToken("");

    Dispatch(State::ExitProjectAction{});
}

void MainScreen::HandleSelectProject(const std::string& server) {
    _projectModalError.clear();
    if (!_configManager.SwitchActiveProject(server)) {
        _projectModalError = "Project '" + server + "' not found in config.";
        Dispatch(State::ShowToastAction{
            .message = _projectModalError,
            .severity = State::ToastSeverity::Error,
        });
        return;
    }

    ++_sessionGeneration;
    _healthChecker.Stop();
    _eventSubscriber.Stop();

    auto session = _configManager.GetActiveSession();
    if (!session.has_value() || session->authToken.empty()) {
        _backendClient.SetTargetServer(server);
        _backendClient.SetAuthToken("");
        Dispatch(State::SetSessionAction{
            .server = server,
            .userId = 0,
            .userName = "",
            .token = "",
        });
        Dispatch(State::OpenModalAction{State::ModalType::AuthModal});
        return;
    }

    _backendClient.SetTargetServer(server);
    _backendClient.SetAuthToken(session->authToken);

    Dispatch(State::SetSessionAction{
        .server = server,
        .userId = session->userId,
        .userName = session->userName,
        .token = session->authToken,
    });
    Dispatch(
        State::SetConnectionStatusAction{State::ConnectionStatus::Connecting});
    Dispatch(State::CloseModalAction{});
    Dispatch(State::ShowToastAction{
        .message = "Switched to project " + server,
        .severity = State::ToastSeverity::Success,
    });

    _healthChecker.Start();
    _eventSubscriber.Start();
    FetchInitialData();
}

Common::DetachedTask MainScreen::HandleDeleteProject(std::string server,
                                                     bool forceLocal) {
    const auto& servers = _configManager.GetConfig().servers;
    auto it = servers.find(server);
    if (it == servers.end()) {
        co_return;
    }
    const Config::ServerEntry entry = it->second;

    if (forceLocal || entry.userId <= 0 || entry.authToken.empty()) {
        _configManager.RemoveProject(server);
        _projectModalError.clear();
        Dispatch(State::ShowToastAction{
            .message = "Project '" + server + "' removed from config.",
            .severity = State::ToastSeverity::Info,
        });
        co_return;
    }

    if (_isDeletingProject.exchange(true)) {
        co_return;
    }
    _projectModalError.clear();

    co_await _executor.Background();
    if (_executor.IsStopped()) {
        _isDeletingProject = false;
        co_return;
    }

    Common::Result<bool> res(Common::AppError{
        .code = Common::AppErrorCode::INTERNAL_ERROR,
        .message = "Client unavailable",
        .details = "",
    });

    if (_backendClient.GetTargetServer() ==
        "custom_channel") { // TODO(aukvary): сделать отдельной константой или
                            // через std::variant<std::string, что-то другое>
        _backendClient.SetAuthToken(entry.authToken);
        res = _backendClient.DeleteUser(entry.userId);
    } else {
        Grpc::BackendClient deleteClient(server, entry.authToken);
        res = deleteClient.DeleteUser(entry.userId);
    }

    co_await _executor.Ui();
    if (_executor.IsStopped()) {
        _isDeletingProject = false;
        co_return;
    }

    _isDeletingProject = false;
    res.Match(
        [this, &server](const auto&) {
            _configManager.RemoveProject(server);
            _projectModalError.clear();

            _state = Reducer::Reduce(
                _state,
                State::ShowToastAction{
                    .message = "Project '" + server +
                               "' deleted and user removed from server.",
                    .severity = State::ToastSeverity::Success,
                });
        },
        [this, &server](const Common::AppError& err) {
            using enum Common::AppErrorCode;

            switch (err.code) {
            case UNAUTHENTICATED:
            case NOT_FOUND:
                _configManager.RemoveProject(server);
                _projectModalError.clear();

                _state = Reducer::Reduce(
                    _state,
                    State::ShowToastAction{
                        .message = "Project '" + server +
                                   "' removed (user inactive on server).",
                        .severity = State::ToastSeverity::Info,
                    });
                break;

            default:
                _projectModalError =
                    "Failed to delete user from server: " + err.message;

                _state = Reducer::Reduce(
                    _state, State::ShowToastAction{
                                .message = _projectModalError,
                                .severity = State::ToastSeverity::Error,
                            });
                break;
            }
        });
}

Common::DetachedTask MainScreen::HandleAuthSubmit(std::string server,
                                                  std::string name,
                                                  std::string inviteKey) {
    const auto generation = ++_sessionGeneration;
    _healthChecker.Stop();
    _eventSubscriber.Stop();

    co_await _executor.Background();
    if (_executor.IsStopped() || generation != _sessionGeneration.load()) {
        co_return;
    }

    _backendClient.SetTargetServer(server);
    _backendClient.SetAuthToken("");
    auto res = _backendClient.AddUser(name, inviteKey);

    co_await _executor.Ui();
    if (_executor.IsStopped() || generation != _sessionGeneration.load()) {
        co_return;
    }
    res.Match(
        [this, &server](const aquarium::api::User& user) {
            _configManager.SaveProjectSession(server, user.id(), user.name(),
                                              user.key());
            _backendClient.SetAuthToken(user.key());

            Dispatch(State::SetSessionAction{
                .server = server,
                .userId = user.id(),
                .userName = user.name(),
                .token = user.key(),
            });

            Dispatch(State::SetConnectionStatusAction{
                State::ConnectionStatus::Connecting});
            Dispatch(State::CloseModalAction{});
            Dispatch(State::ShowToastAction{
                .message = "Successfully registered as " + user.name() + "!",
                .severity = State::ToastSeverity::Success,
            });
            _healthChecker.Start();
            _eventSubscriber.Start();
            FetchInitialData();
        },
        [this](const auto& err) {
            Dispatch(State::ShowToastAction{
                .message = "Registration failed: " + err.message,
                .severity = State::ToastSeverity::Error,
            });
        });
}

Component MainScreen::BuildLayout() {
    auto sidebar = CreateNavigationSidebar(_state, [this](ViewType view) {
        Dispatch(State::NavigateToViewAction{view});
    });

    auto statusBar = Components::CreateStatusBar(_state);

    auto taskBoard = Views::CreateTaskBoardView(
        _state, [this](const State::Action& a) { Dispatch(a); }, _backendClient,
        _executor);

    auto reviewView = Views::CreateReviewView(
        _state, [this](const State::Action& a) { Dispatch(a); }, _backendClient,
        _executor);

    auto createTaskView = Views::CreateCreateTaskView(
        _state, [this](const State::Action& a) { Dispatch(a); }, _backendClient,
        _executor);

    auto tabWorkspace = Container::Tab({taskBoard, reviewView, createTaskView},
                                       &_activeTabIndex);

    auto middleContainer = Container::Horizontal({
        sidebar,
        tabWorkspace,
    });

    auto rootContainer = Container::Vertical({
        middleContainer,
        statusBar,
    });

    auto layoutRenderer =
        Renderer(rootContainer, [this, sidebar, tabWorkspace, statusBar] {
            auto termSize = Terminal::Size();
            if (termSize.dimx > 0 && termSize.dimy > 0 &&
                (termSize.dimx < 80 || termSize.dimy < 24)) {
                return RenderTerminalTooSmallWarning(termSize.dimx,
                                                     termSize.dimy, 80, 24);
            }
            return vbox({
                RenderHeader(),
                hbox({
                    sidebar->Render(),
                    tabWorkspace->Render() | flex,
                }) | flex,
                separator(),
                statusBar->Render(),
            });
        });

    auto authModal = Views::CreateAuthModal(
        _state,
        Views::AuthModalCallbacks{
            .onSubmit =
                [this](const std::string& s, const std::string& n,
                       const std::string& k) { HandleAuthSubmit(s, n, k); },
            .onCancel =
                [this] {
                    if (!_state.session.IsAuthenticated()) {
                        Dispatch(State::OpenModalAction{
                            State::ModalType::ProjectModal});
                    } else {
                        Dispatch(State::CloseModalAction{});
                    }
                },
        });

    auto projectModal = Views::CreateProjectModal(
        _state, Views::ProjectModalCallbacks{
                    .getProjects =
                        [this] {
                            std::vector<Views::ProjectEntryView> result;
                            auto saved = _configManager.GetSavedProjects();
                            result.reserve(saved.size());
                            for (const auto& p : saved) {
                                result.push_back(Views::ProjectEntryView{
                                    .server = p.server,
                                    .userId = p.entry.userId,
                                    .userName = p.entry.userName,
                                });
                            }
                            return result;
                        },
                    .onSelectProject =
                        [this](const std::string& server) {
                            HandleSelectProject(server);
                        },
                    .onAddProject =
                        [this] {
                            _projectModalError.clear();
                            Dispatch(State::OpenModalAction{
                                State::ModalType::AuthModal});
                        },
                    .onDeleteProject =
                        [this](const std::string& server, bool forceLocal) {
                            HandleDeleteProject(server, forceLocal);
                        },
                    .getErrorMessage = [this] { return _projectModalError; },
                    .isBusy = [this] { return _isDeletingProject.load(); },
                    .onClearError = [this] { _projectModalError.clear(); },
                });

    auto withAuthModal = Modal(layoutRenderer, authModal, &_showAuthModal);
    auto modalContainer =
        Modal(withAuthModal, projectModal, &_showProjectModal);

    return Make<GlobalEventFilter>(
        modalContainer, [this] { _screen.ExitLoopClosure()(); },
        [this] { ExitToProjectSelector(); },
        [this](ViewType v) {
            if (_state.activeModal == State::ModalType::None) {
                Dispatch(State::NavigateToViewAction{v});
            }
        },
        [this] {
            if (_state.activeModal != State::ModalType::ProjectModal &&
                _state.activeModal != State::ModalType::AuthModal) {
                Dispatch(State::CloseModalAction{});
            }
            Dispatch(State::DismissToastAction{});
        });
}

void MainScreen::Run() {
    if (_state.session.IsAuthenticated()) {
        _healthChecker.Start();
        _eventSubscriber.Start();
        FetchInitialData();
    }
    auto rootComponent = BuildLayout();
    _screen.Loop(rootComponent);
}

} // namespace Aquarium::UI
