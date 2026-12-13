#include "./Reducer.hpp"

#include <algorithm>
#include <array>
#include <cctype>
#include <charconv>
#include <chrono>
#include <string>
#include <string_view>
#include <unordered_set>
#include <utility>
#include <vector>

namespace Aquarium::State {

namespace {

std::string_view Trim(std::string_view str) noexcept {
    size_t first = str.find_first_not_of(" \t\n\r");
    if (first == std::string_view::npos) {
        return {};
    }
    size_t last = str.find_last_not_of(" \t\n\r");
    return str.substr(first, last - first + 1);
}

void ToLowerUtf8Into(std::string_view str, std::string& result) {
    result.clear();
    result.reserve(str.size());
    for (size_t i = 0; i < str.size(); i++) {
        auto c = static_cast<unsigned char>(str[i]);
        if (c == 0xD0 && i + 1 < str.size()) {
            auto next = static_cast<unsigned char>(str[i + 1]);
            if (next >= 0x90 && next <= 0x9F) {
                result.push_back(static_cast<char>(0xD0));
                result.push_back(static_cast<char>(next + 0x20));
                i++;
                continue;
            }
            if (next >= 0xA0 && next <= 0xAF) {
                result.push_back(static_cast<char>(0xD1));
                result.push_back(static_cast<char>(next - 0x20));
                i++;
                continue;
            }
            if (next == 0x81) {
                result.push_back(static_cast<char>(0xD1));
                result.push_back(static_cast<char>(0x91));
                i++;
                continue;
            }
        }
        result.push_back(static_cast<char>(std::tolower(c)));
    }
}

bool ContainsLowerNeedle(
    std::string_view haystack,
    std::string_view lowerNeedle,
    std::string& scratch
) {
    if (lowerNeedle.empty()) {
        return true;
    }
    ToLowerUtf8Into(haystack, scratch);
    return scratch.find(lowerNeedle) != std::string::npos;
}

void EnsureValidSelectionForFilter(AppState& state) {
    auto filtered = state.GetFilteredTasks();
    if (state.selectedTaskId.has_value()) {
        for (const auto* t : filtered) {
            if (t->id() == *state.selectedTaskId) {
                return;
            }
        }
    }
    state.selectedTaskId = filtered.empty()
                               ? std::nullopt
                               : std::make_optional(filtered.front()->id());
    state.activeComments.clear();
}

} // namespace

const aquarium::api::Task* AppState::GetSelectedTask() const {
    if (!selectedTaskId.has_value()) {
        return nullptr;
    }
    for (const auto& task : tasks) {
        if (task.id() == *selectedTaskId) {
            return &task;
        }
    }
    return nullptr;
}

const aquarium::api::User* AppState::FindUser(std::int64_t id) const {
    for (const auto& user : users) {
        if (user.id() == id) {
            return &user;
        }
    }
    return nullptr;
}

bool AppState::IsTaskAssignedAsWorker(const aquarium::api::Task& task) const {
    if (session.userId <= 0) {
        return false;
    }
    for (int i = 0; i < task.workerids_size(); i++) {
        if (task.workerids(i) == session.userId) {
            return true;
        }
    }
    return false;
}

bool AppState::IsTaskAssignedAsChecker(const aquarium::api::Task& task) const {
    return session.userId > 0 && task.has_checkerid() &&
           task.checkerid() == session.userId;
}

std::vector<const aquarium::api::Task*> AppState::GetFilteredTasks() const {
    const bool isReview = currentView == ViewType::Review;

    std::string lowerNeedle;
    std::string lowerScratch;

    ToLowerUtf8Into(Trim(filter.searchQuery), lowerNeedle);

    auto filteredTasks =
        tasks | std::views::filter([this, isReview](const auto& task) {
            return !filter.onlyMyTasks ||
                   (isReview ? IsTaskAssignedAsChecker(task)
                             : IsTaskAssignedAsWorker(task));
        }) |
        std::views::filter([this, isReview](const auto& task) {
            return isReview
                       ? task.status() == aquarium::api::TaskStatus::IN_REVIEW
                       : !filter.statusFilter.has_value() ||
                             task.status() == *filter.statusFilter;
        }) |
        std::views::filter([&](const auto& task) {
            if (lowerNeedle.empty()) {
                return true;
            }

            std::array<char, 24> idBuf{};
            const auto [idEnd, ec] = std::to_chars(
                idBuf.data(), idBuf.data() + idBuf.size(), task.id()
            );

            const std::string_view idView(
                idBuf.data(), static_cast<std::size_t>(idEnd - idBuf.data())
            );

            return idView.find(lowerNeedle) != std::string_view::npos ||
                   ContainsLowerNeedle(
                       task.title(), lowerNeedle, lowerScratch
                   ) ||
                   ContainsLowerNeedle(
                       task.description(), lowerNeedle, lowerScratch
                   );
        }) |
        std::views::transform([](const auto& task) { return &task; });

    return {filteredTasks.begin(), filteredTasks.end()};
}

AppState Reduce(AppState state, const Action& action) {
    auto updateTask = [&state](const auto& task) {
        for (auto& t : state.tasks) {
            if (t.id() == task.id()) {
                t = task;
                break;
            }
        }
    };

    auto upsertComment = [&state](const auto& comment) {
        auto it = std::ranges::find_if(
            state.activeComments,
            [&comment](const auto& c) { return c.id() == comment.id(); }
        );

        if (it == state.activeComments.end()) {
            state.activeComments.push_back(comment);
        } else {
            *it = comment;
        }
    };

    std::visit(
        [&](const auto& a) {
            using T = std::decay_t<decltype(a)>;

            if constexpr (std::is_same_v<T, NavigateToViewAction>) {
                state.currentView = a.view;

                if (a.view == ViewType::Tasks || a.view == ViewType::Review) {
                    EnsureValidSelectionForFilter(state);
                }
            } else if constexpr (std::is_same_v<T, OpenModalAction>) {
                state.activeModal = a.modal;
            } else if constexpr (std::is_same_v<T, CloseModalAction>) {
                state.activeModal = ModalType::None;
            } else if constexpr (std::is_same_v<T, SelectTaskAction>) {
                if (state.selectedTaskId != a.taskId) {
                    state.selectedTaskId = a.taskId;
                    state.activeComments.clear();
                }
            } else if constexpr (std::is_same_v<T, SetStatusFilterAction>) {
                state.filter.statusFilter = a.status;
            } else if constexpr (std::is_same_v<T, SetSearchQueryAction>) {
                state.filter.searchQuery = a.query;
            } else if constexpr (std::is_same_v<T, SetOnlyMyTasksAction>) {
                state.filter.onlyMyTasks = a.onlyMyTasks;
                EnsureValidSelectionForFilter(state);
            } else if constexpr (std::is_same_v<T, ToggleOnlyMyTasksAction>) {
                state.filter.onlyMyTasks = !state.filter.onlyMyTasks;
                EnsureValidSelectionForFilter(state);
            } else if constexpr (std::is_same_v<T, ShowToastAction>) {
                state.activeToast = ToastMessage{
                    .message = a.message,
                    .severity = a.severity,
                    .expiryTime = std::chrono::steady_clock::now() + a.duration,
                };
            } else if constexpr (std::is_same_v<T, DismissToastAction>) {
                state.activeToast = std::nullopt;
            } else if constexpr (std::is_same_v<T, SetConnectionStatusAction>) {
                state.connectionStatus = a.status;
            } else if constexpr (std::is_same_v<T, SetSessionAction>) {
                state.session.serverHost = a.server;
                state.session.userId = a.userId;
                state.session.userName = a.userName;
                state.session.authToken = a.token;
            } else if constexpr (std::is_same_v<T, ExitProjectAction>) {
                state.session = SessionState{};
                state.session.serverHost.clear();
                state.tasks.clear();
                state.selectedTaskId = std::nullopt;
                state.activeComments.clear();
                state.users.clear();
                state.filter = FilterState{};
                state.isLoadingTasks = false;
                state.isLoadingComments = false;
                state.isLoadingUsers = false;
                state.connectionStatus = ConnectionStatus::Offline;
                state.currentView = ViewType::Tasks;
                state.activeModal = ModalType::ProjectModal;
            } else if constexpr (std::is_same_v<T, SetLoadingTasksAction>) {
                state.isLoadingTasks = a.loading;
            } else if constexpr (std::is_same_v<T, TasksLoadedAction>) {
                state.tasks.assign(a.tasks.begin(), a.tasks.end());
                state.isLoadingTasks = false;

                if (state.selectedTaskId.has_value()) {
                    const bool missing = std::ranges::none_of(
                        state.tasks, [&state](const auto& task) {
                            return task.id() == *state.selectedTaskId;
                        }
                    );

                    if (missing) {
                        state.selectedTaskId =
                            state.tasks.empty()
                                ? std::nullopt
                                : std::make_optional(state.tasks.front().id());

                        state.activeComments.clear();
                    }
                } else if (!state.tasks.empty()) {
                    state.selectedTaskId = state.tasks.front().id();
                }
            } else if constexpr (std::is_same_v<T, SetLoadingCommentsAction>) {
                state.isLoadingComments = a.loading;
            } else if constexpr (std::is_same_v<T, CommentsLoadedAction>) {
                if (state.selectedTaskId == a.taskId) {
                    state.isLoadingComments = false;

                    state.activeComments.assign(
                        a.comments.begin(), a.comments.end()
                    );
                }
            } else if constexpr (std::is_same_v<T, SetLoadingUsersAction>) {
                state.isLoadingUsers = a.loading;
            } else if constexpr (std::is_same_v<T, UsersLoadedAction>) {
                state.users = a.users;
                state.isLoadingUsers = false;
            } else if constexpr (std::is_same_v<T, TaskCreatedAction>) {
                auto it =
                    std::ranges::find_if(state.tasks, [&a](const auto& t) {
                        return t.id() == a.task.id();
                    });

                if (it != state.tasks.end()) {
                    *it = a.task;
                } else {
                    state.tasks.insert(state.tasks.begin(), a.task);
                }

                if (!state.selectedTaskId.has_value()) {
                    state.selectedTaskId = a.task.id();
                }
            } else if constexpr (std::is_same_v<T, TaskUpdatedAction>) {
                updateTask(a.task);
            } else if constexpr (std::is_same_v<T, TaskStatusChangedAction>) {
                for (auto& t : state.tasks) {
                    if (t.id() == a.taskId) {
                        t.set_status(a.newStatus);
                        break;
                    }
                }
            } else if constexpr (std::is_same_v<T, TaskDeletedAction>) {
                std::erase_if(state.tasks, [&a](const auto& t) {
                    return t.id() == a.taskId;
                });

                if (state.selectedTaskId == a.taskId) {
                    state.selectedTaskId =
                        state.tasks.empty()
                            ? std::nullopt
                            : std::make_optional(state.tasks.front().id());

                    state.activeComments.clear();
                }
            } else if constexpr (std::is_same_v<T, CommentAddedAction>) {
                if (state.selectedTaskId == a.comment.taskid()) {
                    upsertComment(a.comment);
                }
            } else if constexpr (std::is_same_v<T, TaskRejectedAction>) {
                updateTask(a.task);

                if (state.selectedTaskId == a.task.id()) {
                    upsertComment(a.comment);
                }
            }
        },
        action
    );

    return state;
}

} // namespace Aquarium::State
