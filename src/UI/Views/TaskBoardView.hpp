#pragma once

#include "Common/CoroutineExecutor.hpp"
#include "Grpc/BackendClient.hpp"
#include "State/Actions.hpp"
#include "State/AppState.hpp"
#include "UI/Components/RemarksPane.hpp"
#include "UI/Components/TaskDetailsPane.hpp"
#include "UI/UIHelpers.hpp"

#include <algorithm>
#include <atomic>
#include <Common/TimeUtils.hpp>
#include <cstdint>
#include <ftxui/component/component.hpp>
#include <ftxui/component/component_base.hpp>
#include <ftxui/component/event.hpp>
#include <ftxui/dom/elements.hpp>
#include <functional>
#include <memory>
#include <string>
#include <utility>
#include <vector>

namespace Aquarium::UI::Views {
using TaskStatus = aquarium::api::TaskStatus;
constexpr std::array<std::pair<std::string_view, std::optional<TaskStatus>>, 7>
    kFilters = {{
        {"ALL", std::nullopt},
        {"PLAN", TaskStatus::PLAN},
        {"ACTIVE", TaskStatus::ACTIVE},
        {"IN_REVIEW", TaskStatus::IN_REVIEW},
        {"COMPLETE", TaskStatus::COMPLETE},
        {"VERIFIED", TaskStatus::VERIFIED},
        {"ARCHIVE", TaskStatus::ARCHIVE},
    }};

class SearchInputWrapper : public ftxui::ComponentBase {
private:
    std::string _query;
    const State::AppState& _state;
    std::function<void(const State::Action&)> _dispatch;
    std::string _lastQuery;

    void SyncQuery() {
        if (_query != _lastQuery) {
            _lastQuery = _query;
            _dispatch(State::SetSearchQueryAction{_lastQuery});
        }
    }

public:
    SearchInputWrapper(
        ftxui::Component& filterBar,
        const State::AppState& state,
        const std::function<void(const State::Action&)>& dispatch)
        : _state(state), _dispatch(dispatch), _lastQuery(_query) {
        ftxui::InputOption searchOpt;
        searchOpt.multiline = false;
        searchOpt.on_change = [dispatch, this] {
            dispatch(State::SetSearchQueryAction{_query});
        };
        searchOpt.on_enter = [filterBar] {
            if (filterBar) {
                filterBar->TakeFocus();
            }
        };

        Add(ftxui::Input(&_query, "Search (/)...", searchOpt));
    }

    [[nodiscard]]
    std::string* GetQuery() {
        return &_query;
    }

    bool OnEvent(ftxui::Event event) override {
        bool handled = ComponentBase::OnEvent(event);
        SyncQuery();
        return handled;
    }

    ftxui::Element Render() override {
        if (_lastQuery == _query && _query != _state.filter.searchQuery) {
            _query = _state.filter.searchQuery;
            _lastQuery = _query;
        } else {
            SyncQuery();
        }
        return ftxui::ComponentBase::Render();
    }
};
template <std::size_t SIZE>
ftxui::Component
CreateTaskBoardView(const State::AppState& state,
                    const std::function<void(const State::Action&)>& dispatch,
                    Grpc::BackendClient& client,
                    Common::CoroutineExecutor<SIZE>& executor) {
    auto commentFetchSeq = std::make_shared<std::atomic<std::uint64_t>>(0);

    auto selectTaskAndFetchComments =
        [dispatch, &client, &executor,
         commentFetchSeq](std::int64_t taskId) -> Common::DetachedTask {
        dispatch(State::SelectTaskAction{taskId});
        if (!client.HasChannel()) {
            co_return;
        }
        const auto seq =
            commentFetchSeq->fetch_add(1, std::memory_order_acq_rel) + 1;
        dispatch(State::SetLoadingCommentsAction{true});
        co_await executor.Background();
        if (executor.IsStopped() ||
            seq != commentFetchSeq->load(std::memory_order_acquire)) {
            co_return;
        }
        auto commentsRes = client.GetComments(taskId);
        if (executor.IsStopped() ||
            seq != commentFetchSeq->load(std::memory_order_acquire)) {
            co_return;
        }
        commentsRes.Match(
            [&dispatch, taskId](const auto& value) {
                dispatch(State::CommentsLoadedAction{
                    .taskId = taskId,
                    .comments = std::move(value),
                });
            },
            [&dispatch](const auto&) {
                dispatch(State::SetLoadingCommentsAction{false});
            });
    };

    auto btnScopeToggle = CreateTaskScopeToggleButton(state, dispatch);
    ftxui::Components filterButtons;
    filterButtons.reserve(kFilters.size());
    for (const auto& [name, statusOpt] : kFilters) {
        auto btn = Button(
            std::string(name),
            [dispatch, statusOpt = statusOpt] {
                dispatch(State::SetStatusFilterAction{statusOpt});
            },
            ftxui::ButtonOption::Simple());
        filterButtons.push_back(std::move(btn));
    }
    auto filterBar = ftxui::Container::Horizontal(std::move(filterButtons));

    auto searchField = Make<SearchInputWrapper>(filterBar, state, dispatch);

    auto updateTaskStatus =
        [dispatch, &client,
         &executor](std::int64_t taskId,
                    TaskStatus targetStatus) -> Common::DetachedTask {
        co_await executor.Background();
        if (executor.IsStopped()) {
            co_return;
        }
        auto res = client.UpdateTaskStatus(taskId, targetStatus);
        if (executor.IsStopped()) {
            co_return;
        }
        res.Match(
            [&dispatch, taskId](const auto& value) {
                const auto updatedStatus = value.status();
                dispatch(State::TaskUpdatedAction{value});
                std::string toastMsg = "Task #" + std::to_string(taskId);
                toastMsg += " moved to ";
                toastMsg += GetStatusBadge(updatedStatus).text;
                dispatch(State::ShowToastAction{
                    .message = std::move(toastMsg),
                    .severity = State::ToastSeverity::Success,
                });
            },
            [&dispatch](const auto& err) {
                dispatch(State::ShowToastAction{
                    .message = err.message,
                    .severity = State::ToastSeverity::Error,
                });
            });
    };

    static Components::TaskDetailsCallbacks detailsCallbacks{
        .onPassTask =
            [updateTaskStatus](std::int64_t taskId) {
                updateTaskStatus(taskId, TaskStatus::COMPLETE);
            },
        .onToggleArchive =
            [&state, updateTaskStatus](std::int64_t taskId) {
                auto task = state.GetSelectedTask();
                if (task == nullptr) {
                    return;
                }
                const auto targetStatus = task->status() == TaskStatus::ARCHIVE
                                              ? TaskStatus::ACTIVE
                                              : TaskStatus::ARCHIVE;
                updateTaskStatus(taskId, targetStatus);
            },
        .onAssignWorker = [&state, dispatch, &client, &executor](
                              std::int64_t taskId) -> Common::DetachedTask {
            const auto userId = state.session.userId;
            if (userId == 0) {
                dispatch(State::ShowToastAction{
                    .message = "Cannot assign: unauthenticated user.",
                    .severity = State::ToastSeverity::Warning,
                });
                co_return;
            }
            co_await executor.Background();
            if (executor.IsStopped()) {
                co_return;
            }
            auto res = client.AssignWorker(taskId, userId);
            if (executor.IsStopped()) {
                co_return;
            }
            res.Match(
                [&dispatch, taskId](const auto& value) {
                    dispatch(State::TaskUpdatedAction{value});
                    dispatch(State::ShowToastAction{
                        .message =
                            "Assigned you to task #" + std::to_string(taskId),
                        .severity = State::ToastSeverity::Success,
                    });
                },
                [&dispatch](const auto& err) {
                    dispatch(State::ShowToastAction{
                        .message = err.message,
                        .severity = State::ToastSeverity::Error,
                    });
                });
        },
        .onDeleteTask = [dispatch, &client, &executor](
                            std::int64_t taskId) -> Common::DetachedTask {
            co_await executor.Background();
            if (executor.IsStopped()) {
                co_return;
            }
            auto res = client.DeleteTask(taskId);
            if (executor.IsStopped()) {
                co_return;
            }
            res.Match(
                [&dispatch, taskId](const auto&) {
                    dispatch(State::TaskDeletedAction{taskId});
                    dispatch(State::ShowToastAction{
                        .message =
                            "Task #" + std::to_string(taskId) + " deleted.",
                        .severity = State::ToastSeverity::Info,
                    });
                },
                [&dispatch](const auto& err) {
                    dispatch(State::ShowToastAction{
                        .message = err.message,
                        .severity = State::ToastSeverity::Error,
                    });
                });
        },
    };
    auto detailsPane =
        Components::CreateTaskDetailsPane(state, &detailsCallbacks);

    Components::RemarksCallbacks remarksCallbacks{
        .onAddComment = [&state, dispatch, &client, &executor](
                            std::int64_t taskId,
                            std::string content) -> Common::DetachedTask {
            const auto authorId = state.session.userId > 0
                                      ? std::make_optional(state.session.userId)
                                      : std::nullopt;
            co_await executor.Background();
            if (executor.IsStopped()) {
                co_return;
            }
            auto res = client.AddComment(
                taskId, content, aquarium::api::CommentType::COMMENT_GENERAL,
                authorId);
            if (executor.IsStopped()) {
                co_return;
            }
            res.Match(
                [&dispatch, taskId](const auto&) {
                    dispatch(State::TaskDeletedAction{taskId});
                    dispatch(State::ShowToastAction{
                        .message =
                            "Task #" + std::to_string(taskId) + " deleted.",
                        .severity = State::ToastSeverity::Info,
                    });
                },
                [&dispatch](const auto& err) {
                    dispatch(State::ShowToastAction{
                        .message = err.message,
                        .severity = State::ToastSeverity::Error,
                    });
                });
        },
    };
    auto remarksPane =
        Components::CreateRemarksPane(state, std::move(remarksCallbacks));

    auto leftContainer =
        ftxui::Container::Vertical({btnScopeToggle, filterBar, searchField});

    auto leftRenderer = ftxui::Renderer(
        leftContainer, [&state, btnScopeToggle, filterBar, searchField,
                        selectTaskAndFetchComments] {
            ftxui::Elements filterElements;
            filterElements.reserve(kFilters.size());
            for (size_t i = 0; i < kFilters.size(); ++i) {
                const auto& [name, statusOpt] = kFilters[i];
                bool isActive = state.filter.statusFilter == statusOpt;
                auto btnElem = filterBar->ChildAt(i)->Render();
                if (isActive) {
                    filterElements.push_back(btnElem |
                                             color(ftxui::Color::CyanLight) |
                                             ftxui::bold | ftxui::inverted);
                } else {
                    filterElements.push_back(btnElem);
                }
            }
            auto filtersHeader = ftxui::vbox({
                ftxui::hbox({
                    ftxui::text("FILTERS:") | ftxui::bold |
                        color(ftxui::Color::CyanLight),
                    ftxui::filler(),
                    btnScopeToggle->Render(),
                }),
                hflow(std::move(filterElements)),
            });

            auto filteredTasks = state.GetFilteredTasks();
            ftxui::Elements taskRows;
            if (filteredTasks.empty()) {
                taskRows.push_back(ftxui::text("No tasks found.") | ftxui::dim |
                                   ftxui::center);
            } else {
                taskRows.reserve(filteredTasks.size());
                for (const auto* task : filteredTasks) {
                    bool isSelected = state.selectedTaskId.has_value() &&
                                      *state.selectedTaskId == task->id();

                    std::string idStr = "#" + std::to_string(task->id()) + " ";
                    auto idElem = ftxui::text(idStr) | ftxui::bold;
                    auto badgeElem = RenderStatusBadge(task->status());
                    auto titleElem =
                        ftxui::text(" " + task->title()) | ftxui::flex;

                    auto row = ftxui::hbox({
                        idElem,
                        badgeElem,
                        titleElem,
                    });

                    if (isSelected) {
                        taskRows.push_back(
                            ftxui::select(row | color(ftxui::Color::CyanLight) |
                                          ftxui::bold | ftxui::inverted));
                    } else {
                        taskRows.push_back(row);
                    }
                }
            }

            auto taskListArea =
                vbox(std::move(taskRows)) | ftxui::yframe | ftxui::flex;

            return ftxui::vbox({
                       filtersHeader,
                       ftxui::separator(),
                       searchField->Render(),
                       ftxui::separator(),
                       taskListArea,
                   }) |
                   ftxui::border;
        });

    auto mainColumns = ftxui::Container::Horizontal({
        leftRenderer,
        detailsPane,
        remarksPane,
    });

    auto fullLayout =
        ftxui::Renderer(mainColumns, [leftRenderer, detailsPane, remarksPane] {
            return ftxui::hbox({
                leftRenderer->Render() | size(ftxui::WIDTH, ftxui::EQUAL, 36),
                ftxui::separator(),
                detailsPane->Render() | ftxui::flex,
                ftxui::separator(),
                remarksPane->Render() | size(ftxui::WIDTH, ftxui::EQUAL, 36),
            });
        });

    return ftxui::CatchEvent(fullLayout, [&state, dispatch, searchField,
                                          searchQuery = searchField->GetQuery(),
                                          filterBar, remarksPane,
                                          selectTaskAndFetchComments](
                                             ftxui::Event event) mutable {
        if (event == ftxui::Event::Character('/') && !searchField->Focused() &&
            !remarksPane->Focused()) {
            searchField->TakeFocus();
            return true;
        }

        if (searchField->Focused()) {
            if (event == ftxui::Event::Escape) {
                if (!searchQuery->empty()) {
                    searchQuery->clear();
                    dispatch(State::SetSearchQueryAction{""});
                }
                filterBar->TakeFocus();
                return true;
            }
            if (event == ftxui::Event::Return) {
                filterBar->TakeFocus();
                return true;
            }
            return false;
        }

        if (remarksPane->Focused()) {
            return false;
        }

        if (event == ftxui::Event::Character('m')) {
            dispatch(State::ToggleOnlyMyTasksAction{});
            return true;
        }

        if (event == ftxui::Event::Character('f')) {
            size_t currentIndex = 0;
            for (size_t i = 0; i < kFilters.size(); ++i) {
                if (state.filter.statusFilter == kFilters[i].second) {
                    currentIndex = i;
                    break;
                }
            }
            size_t nextIndex = (currentIndex + 1) % kFilters.size();
            dispatch(State::SetStatusFilterAction{kFilters[nextIndex].second});
            return true;
        }

        if (event == ftxui::Event::Character('j') ||
            event == ftxui::Event::ArrowDown) {
            auto tasks = state.GetFilteredTasks();
            if (!tasks.empty()) {
                int currentIndex = -1;
                for (size_t i = 0; i < tasks.size(); ++i) {
                    if (state.selectedTaskId.has_value() &&
                        tasks[i]->id() == *state.selectedTaskId) {
                        currentIndex = static_cast<int>(i);
                        break;
                    }
                }
                int nextIndex = std::min(currentIndex + 1,
                                         static_cast<int>(tasks.size() - 1));
                selectTaskAndFetchComments(tasks[nextIndex]->id());
                return true;
            }
        }

        if (event == ftxui::Event::Character('k') ||
            event == ftxui::Event::ArrowUp) {
            auto tasks = state.GetFilteredTasks();
            if (!tasks.empty()) {
                int currentIndex = 0;
                for (size_t i = 0; i < tasks.size(); ++i) {
                    if (state.selectedTaskId.has_value() &&
                        tasks[i]->id() == *state.selectedTaskId) {
                        currentIndex = static_cast<int>(i);
                        break;
                    }
                }
                int prevIndex = std::max(currentIndex - 1, 0);
                selectTaskAndFetchComments(tasks[prevIndex]->id());
                return true;
            }
        }

        return false;
    });
}

} // namespace Aquarium::UI::Views
