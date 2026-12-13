#pragma once

#include "Common/CoroutineExecutor.hpp"
#include "Grpc/BackendClient.hpp"
#include "UI/Components/RemarksPane.hpp"
#include "UI/Components/TaskDetailsPane.hpp"
#include "UI/UIHelpers.hpp"

#include <algorithm>
#include <atomic>
#include <cstdint>
#include <ftxui/component/component.hpp>
#include <ftxui/component/event.hpp>
#include <ftxui/dom/elements.hpp>
#include <memory>
#include <ranges>
#include <string>
#include <TaskStoreService.pb.h>
#include <unordered_set>
#include <utility>
#include <vector>

namespace Aquarium::UI::Views {

using namespace ftxui;
using aquarium::api::Task;
using aquarium::api::TaskStatus;

std::vector<const Task*> GetReviewTasks(const State::AppState& state) {
    auto tasks = state.tasks | std::views::filter([&state](const auto& task) {
                     return task.status() == TaskStatus::IN_REVIEW &&
                            (!state.filter.onlyMyTasks ||
                             state.IsTaskAssignedAsChecker(task));
                 }) |
                 std::views::transform([](const auto& task) { return &task; });

    return {tasks.begin(), tasks.end()};
}

struct ReviewFormState {
    std::string revisionReason;
    std::string reasonError;
};

template <std::size_t SIZE>
Component CreateReviewView(
    const State::AppState& state,
    std::function<void(const State::Action&)> dispatch,
    Grpc::BackendClient& client,
    Common::CoroutineExecutor<SIZE>& executor
) {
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
                dispatch(
                    State::CommentsLoadedAction{
                        .taskId = taskId,
                        .comments = std::move(value),
                    }
                );
            },
            [&dispatch](const auto&) {
                dispatch(State::SetLoadingCommentsAction{false});
            }
        );
    };

    auto detailsPane = Components::CreateTaskDetailsPane(state);

    auto formState = std::make_shared<ReviewFormState>();

    InputOption reasonOpt;
    reasonOpt.multiline = false;
    auto reasonInput =
        Input(&formState->revisionReason, "Revision reason...", reasonOpt);

    auto btnApprove = Button(
        "✓ Approve & Verify",
        [&state, dispatch, &client, &executor]() -> Common::DetachedTask {
            auto task = state.GetSelectedTask();
            if (task == nullptr) {
                co_return;
            }
            const auto taskId = task->id();
            co_await executor.Background();
            if (executor.IsStopped()) {
                co_return;
            }

            auto res = client.UpdateTaskStatus(taskId, TaskStatus::VERIFIED);
            if (executor.IsStopped()) {
                co_return;
            }
            res.Match(
                [&dispatch, taskId](const auto&) {
                    dispatch(
                        State::TaskStatusChangedAction{
                            .taskId = taskId,
                            .newStatus = TaskStatus::VERIFIED,
                        }
                    );
                },
                [&dispatch](const auto& err) {
                    dispatch(
                        State::ShowToastAction{
                            .message = "Failed to approve: " + err.message,
                            .severity = State::ToastSeverity::Error,
                        }
                    );
                }
            );
        },
        ButtonOption::Simple()
    );

    auto btnReject = Button(
        "✗ Reject with Reason",
        [&state, dispatch, &client, &executor,
         formState]() -> Common::DetachedTask {
            auto task = state.GetSelectedTask();
            if (task == nullptr) {
                co_return;
            }
            if (formState->revisionReason.empty()) {
                formState->reasonError = "Revision reason is mandatory.";
                dispatch(
                    State::ShowToastAction{
                        .message =
                            "Cannot reject: revision reason is required.",
                        .severity = State::ToastSeverity::Warning,
                    }
                );
                co_return;
            }
            formState->reasonError.clear();
            const auto taskId = task->id();
            std::string reason = formState->revisionReason;
            co_await executor.Background();
            if (executor.IsStopped()) {
                co_return;
            }
            auto res = client.RejectTask(taskId, std::move(reason));
            co_await executor.Ui();
            if (executor.IsStopped()) {
                co_return;
            }

            res.Match(
                [&dispatch, formState, taskId](const auto& value) {
                    dispatch(
                        State::TaskRejectedAction{
                            .task = value.task(),
                            .comment = value.comment(),
                        }
                    );
                    dispatch(
                        State::ShowToastAction{
                            .message =
                                "Task #" + std::to_string(taskId) +
                                " returned to ACTIVE with revision remarks.",
                            .severity = State::ToastSeverity::Warning,
                        }
                    );
                    formState->revisionReason.clear();
                },
                [&dispatch](const auto& err) {
                    dispatch(
                        State::ShowToastAction{
                            .message = "Failed to reject: " + err.message,
                            .severity = State::ToastSeverity::Error,
                        }
                    );
                }
            );
        },
        ButtonOption::Simple()
    );

    Components::RemarksCallbacks remarksCallbacks{
        .onAddComment = [&state, dispatch, &client, &executor](
                            std::int64_t taskId, std::string content
                        ) -> Common::DetachedTask {
            const auto authorId = state.session.userId > 0
                                      ? std::make_optional(state.session.userId)
                                      : std::nullopt;
            co_await executor.Background();
            if (executor.IsStopped()) {
                co_return;
            }
            auto res = client.AddComment(
                taskId, content, aquarium::api::CommentType::COMMENT_GENERAL,
                authorId
            );
            if (executor.IsStopped()) {
                co_return;
            }

            res.Match(
                [&dispatch](const auto& value) {
                    dispatch(State::CommentAddedAction{value});
                    dispatch(
                        State::ShowToastAction{
                            .message = "Remark posted.",
                            .severity = State::ToastSeverity::Success,
                        }
                    );
                },
                [&dispatch](const auto& err) {
                    dispatch(
                        State::ShowToastAction{
                            .message = err.message,
                            .severity = State::ToastSeverity::Error,
                        }
                    );
                }
            );
        },
    };
    auto remarksPane =
        Components::CreateRemarksPane(state, std::move(remarksCallbacks));

    auto reviewActionsContainer = Container::Vertical({
        btnApprove,
        reasonInput,
        btnReject,
    });

    auto reviewActionsRenderer = Renderer(
        reviewActionsContainer,
        [btnApprove, reasonInput, btnReject, formState] {
            Elements rows = {
                text("REVIEW ACTIONS") | bold | color(Color::CyanLight) |
                    center,
                separator(),
                hbox({
                    filler(),
                    btnApprove->Render() | bold | color(Color::GreenLight),
                    filler(),
                }),
                separator(),
                text("Return for Revision:") | bold | color(Color::YellowLight),
                reasonInput->Render() | borderLight,
            };

            if (!formState->reasonError.empty()) {
                rows.push_back(
                    text(formState->reasonError) | color(Color::RedLight) | bold
                );
            }

            rows.push_back(hbox({
                filler(),
                btnReject->Render() | bold | color(Color::RedLight),
                filler(),
            }));

            return vbox(std::move(rows)) | border;
        }
    );

    auto rightContainer = Container::Vertical({
        reviewActionsRenderer,
        remarksPane,
    });

    auto rightRenderer =
        Renderer(rightContainer, [reviewActionsRenderer, remarksPane] {
            return vbox({
                reviewActionsRenderer->Render(),
                separator(),
                remarksPane->Render() | flex,
            });
        });

    auto btnScopeToggle = CreateTaskScopeToggleButton(state, dispatch);
    auto leftContainer = Container::Vertical({btnScopeToggle});
    auto leftRenderer = Renderer(leftContainer, [&state, btnScopeToggle] {
        auto currentReviewTasks = GetReviewTasks(state);
        Elements taskRows;
        if (currentReviewTasks.empty()) {
            taskRows.push_back(
                text("No tasks awaiting review.") | dim | center
            );
        } else {
            taskRows.reserve(currentReviewTasks.size());
            for (const auto* task : currentReviewTasks) {
                bool isSelected = state.selectedTaskId.has_value() &&
                                  *state.selectedTaskId == task->id();

                std::string idStr = "#" + std::to_string(task->id()) + " ";
                auto idElem = text(idStr) | bold;
                auto badgeElem = RenderStatusBadge(task->status());
                auto titleElem = text(" " + task->title()) | flex;

                auto row = hbox({
                    idElem,
                    badgeElem,
                    titleElem,
                });

                if (isSelected) {
                    taskRows.push_back(
                        row | color(Color::YellowLight) | bold | inverted
                    );
                } else {
                    taskRows.push_back(row);
                }
            }
        }

        auto taskListArea = vbox(std::move(taskRows)) | yframe | flex;

        return vbox({
                   text(
                       "IN REVIEW (" +
                       std::to_string(currentReviewTasks.size()) + ")"
                   ) | bold |
                       color(Color::YellowLight) | center,
                   btnScopeToggle->Render() | center,
                   separator(),
                   taskListArea,
               }) |
               border;
    });

    auto mainColumns = Container::Horizontal({
        leftRenderer,
        detailsPane,
        rightRenderer,
    });

    auto fullLayout =
        Renderer(mainColumns, [leftRenderer, detailsPane, rightRenderer] {
            return hbox({
                leftRenderer->Render() | size(WIDTH, EQUAL, 34),
                separator(),
                detailsPane->Render() | flex,
                separator(),
                rightRenderer->Render() | size(WIDTH, EQUAL, 38),
            });
        });

    return CatchEvent(
        fullLayout, [&state, dispatch, rightRenderer,
                     selectTaskAndFetchComments](Event event) {
            if (rightRenderer->Focused()) {
                return false;
            }

            if (event == Event::Character('m')) {
                dispatch(State::ToggleOnlyMyTasksAction{});
                return true;
            }

            auto currentReviewTasks = GetReviewTasks(state);
            if (event == Event::Character('j') || event == Event::ArrowDown) {
                if (!currentReviewTasks.empty()) {
                    int currentIndex = -1;
                    for (size_t i = 0; i < currentReviewTasks.size(); i++) {
                        if (state.selectedTaskId.has_value() &&
                            currentReviewTasks[i]->id() ==
                                *state.selectedTaskId) {
                            currentIndex = static_cast<int>(i);
                            break;
                        }
                    }
                    int nextIndex = std::min(
                        currentIndex + 1,
                        static_cast<int>(currentReviewTasks.size() - 1)
                    );
                    selectTaskAndFetchComments(
                        currentReviewTasks[nextIndex]->id()
                    );
                    return true;
                }
            }

            if (event == Event::Character('k') || event == Event::ArrowUp) {
                if (!currentReviewTasks.empty()) {
                    int currentIndex = 0;
                    for (size_t i = 0; i < currentReviewTasks.size(); i++) {
                        if (state.selectedTaskId.has_value() &&
                            currentReviewTasks[i]->id() ==
                                *state.selectedTaskId) {
                            currentIndex = static_cast<int>(i);
                            break;
                        }
                    }
                    int prevIndex = std::max(currentIndex - 1, 0);
                    selectTaskAndFetchComments(
                        currentReviewTasks[prevIndex]->id()
                    );
                    return true;
                }
            }

            return false;
        }
    );
}

} // namespace Aquarium::UI::Views
