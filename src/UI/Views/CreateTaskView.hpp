#pragma once

#include "Common/CoroutineExecutor.hpp"
#include "Common/TimeUtils.hpp"
#include "Grpc/BackendClient.hpp"
#include "State/Actions.hpp"
#include "State/AppState.hpp"
#include "UI/UIHelpers.hpp"

#include <charconv>
#include <ftxui/component/component.hpp>
#include <ftxui/component/event.hpp>
#include <ftxui/dom/elements.hpp>
#include <functional>
#include <memory>
#include <ranges>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

namespace Aquarium::UI::Views {
using namespace ftxui;
using aquarium::api::CreateTaskRequest;
using aquarium::api::TaskStatus;

struct CreateTaskFormState {
    std::string title;
    std::string description;
    std::string workers;
    std::string checker;
    std::string dueDate;
    TaskStatus status{TaskStatus::PLAN};
    std::string error;
};

std::string_view TrimAscii(std::string_view sv) noexcept {
    const auto first = sv.find_first_not_of(" \t\n\r\f\v");
    if (first == std::string_view::npos) {
        return {};
    }
    const auto last = sv.find_last_not_of(" \t\n\r\f\v");
    return sv.substr(first, last - first + 1);
}

bool ParseInt64Exact(std::string_view sv, std::int64_t& out) noexcept {
    sv = TrimAscii(sv);
    if (sv.empty()) {
        return false;
    }
    const char* begin = sv.data();
    const char* end = sv.data() + sv.size();
    auto [ptr, ec] = std::from_chars(begin, end, out);
    return ec == std::errc{} && ptr == end;
}

template <std::size_t SIZE>
ftxui::Component
CreateCreateTaskView(const State::AppState& state,
                     std::function<void(const State::Action&)> dispatch,
                     Grpc::BackendClient& client,
                     Common::CoroutineExecutor<SIZE>& executor) {
    auto form = std::make_shared<CreateTaskFormState>();

    ftxui::InputOption singleOpt;
    singleOpt.multiline = false;

    auto titleInput =
        ftxui::Input(&form->title, "Enter task title...", singleOpt);
    auto descInput = ftxui::Input(&form->description,
                                  "Enter detailed description...", singleOpt);
    auto workersInput =
        ftxui::Input(&form->workers, "e.g. 1, 2 (optional)", singleOpt);
    auto checkerInput =
        ftxui::Input(&form->checker, "e.g. 2 (optional)", singleOpt);
    auto dueDateInput =
        ftxui::Input(&form->dueDate, "YYYY-MM-DD (optional)", singleOpt);

    auto btnToggleStatus = ftxui::Button("Toggle Status", [form] {
        if (form->status == TaskStatus::PLAN) {
            form->status = TaskStatus::ACTIVE;
        } else {
            form->status = TaskStatus::PLAN;
        }
    });

    auto submitForm = [&state, dispatch, &client, &executor,
                       form]() -> Common::DetachedTask {
        if (form->title.empty()) {
            form->error = "Task title cannot be empty.";
            co_return;
        }

        if (state.session.userId <= 0) {
            form->error =
                "Cannot create task: unauthenticated user. Please log in.";
            co_return;
        }

        CreateTaskRequest req;
        req.set_title(form->title);
        req.set_description(form->description);
        req.set_authorid(state.session.userId);
        req.set_status(form->status);

        if (!form->workers.empty()) {
            std::string_view remaining(form->workers);
            while (!remaining.empty()) {
                const auto commaPos = remaining.find(',');
                const std::string_view rawToken =
                    commaPos == std::string_view::npos
                        ? remaining
                        : remaining.substr(0, commaPos);
                const std::string_view token = TrimAscii(rawToken);
                if (!token.empty()) {
                    std::int64_t wid = 0;
                    if (!ParseInt64Exact(token, wid)) {
                        form->error = "Invalid worker ID: '";
                        form->error += token;
                        form->error += '\'';
                        co_return;
                    }
                    req.add_workerids(wid);
                }
                if (commaPos == std::string_view::npos) {
                    break;
                }
                remaining.remove_prefix(commaPos + 1);
            }
        }

        if (!form->checker.empty()) {
            std::int64_t cid = 0;
            if (!ParseInt64Exact(form->checker, cid)) {
                form->error = "Invalid checker ID: '" + form->checker + "'";
                co_return;
            }
            req.set_checkerid(cid);
        }

        if (!form->dueDate.empty()) {
            auto tsOpt = Common::ParseDate(form->dueDate);
            if (!tsOpt.has_value()) {
                form->error = "Invalid date format. Expected YYYY-MM-DD.";
                co_return;
            }
            *req.mutable_duedate() = *tsOpt;
        }

        form->error.clear();

        if (!client.HasChannel()) {
            form->error = "Cannot create task: offline or client missing.";
            co_return;
        }

        co_await executor.Background();
        if (executor.IsStopped()) {
            co_return;
        }
        auto res = client.CreateTask(req);
        co_await executor.Ui();
        if (executor.IsStopped()) {
            co_return;
        }
        res.Match(
            [&dispatch](const auto& created) {
                dispatch(State::TaskCreatedAction{created});
                dispatch(State::SelectTaskAction{created.id()});
                dispatch(State::ShowToastAction{
                    .message = "Task #" + std::to_string(created.id()) +
                               " created successfully!",
                    .severity = State::ToastSeverity::Success,
                });
                dispatch(State::NavigateToViewAction{State::ViewType::Tasks});
            },
            [form, &dispatch](const auto& err) {
                form->error = err.message;
                dispatch(State::ShowToastAction{
                    .message = "Task creation failed: " + err.message,
                    .severity = State::ToastSeverity::Error,
                });
            });
    };

    auto btnSubmit = ftxui::Button("Create Task", submitForm);
    auto btnCancel = ftxui::Button("Cancel", [dispatch] {
        dispatch(State::NavigateToViewAction{State::ViewType::Tasks});
    });

    auto formContainer = ftxui::Container::Vertical({
        titleInput,
        descInput,
        workersInput,
        checkerInput,
        btnToggleStatus,
        dueDateInput,
        ftxui::Container::Horizontal({btnSubmit, btnCancel}),
    });

    auto renderer = ftxui::Renderer(formContainer, [&state, titleInput,
                                                    descInput, workersInput,
                                                    checkerInput,
                                                    btnToggleStatus,
                                                    dueDateInput, btnSubmit,
                                                    btnCancel, form] {
        std::string usersSummary = "Available Team Members: ";
        if (state.users.empty()) {
            usersSummary += "None";
        } else {
            usersSummary.reserve(usersSummary.size() + state.users.size() * 16);

            usersSummary += "[" + std::to_string(state.users[0].id()) + "] " +
                            state.users[0].name();
            for (auto& user : state.users | std::ranges::views::drop(1)) {
                usersSummary += ", ";
                usersSummary +=
                    "[" + std::to_string(user.id()) + "] " + user.name();
            }
        }

        ftxui::Elements rows = {
            ftxui::text("CREATE NEW TASK") | ftxui::bold |
                color(ftxui::Color::CyanLight) | ftxui::center,
            ftxui::separator(),
            ftxui::hbox({
                ftxui::text("Title:       ") | ftxui::bold,
                titleInput->Render() | ftxui::flex,
            }),
            ftxui::separator(),
            ftxui::hbox({
                ftxui::text("Description: ") | ftxui::bold,
                descInput->Render() | ftxui::flex,
            }),
            ftxui::separator(),
            ftxui::hbox({
                ftxui::text("Worker IDs:  ") | ftxui::bold,
                workersInput->Render() | ftxui::flex,
            }),
            ftxui::text(usersSummary) | ftxui::dim,
            ftxui::separator(),
            ftxui::hbox({
                ftxui::text("Checker ID:  ") | ftxui::bold,
                checkerInput->Render() | ftxui::flex,
            }),
            ftxui::separator(),
            ftxui::hbox({
                ftxui::text("Status:      ") | ftxui::bold,
                RenderStatusBadge(form->status),
                ftxui::text("  "),
                btnToggleStatus->Render(),
            }),
            ftxui::separator(),
            ftxui::hbox({
                ftxui::text("Due Date:    ") | ftxui::bold,
                dueDateInput->Render() | ftxui::flex,
            }),
        };

        if (!form->error.empty()) {
            rows.push_back(ftxui::separator());
            rows.push_back(ftxui::text(form->error) |
                           color(ftxui::Color::RedLight) | ftxui::bold |
                           ftxui::center);
        }

        rows.push_back(ftxui::separator());
        rows.push_back(ftxui::hbox({
            ftxui::filler(),
            btnSubmit->Render() | ftxui::bold | color(ftxui::Color::GreenLight),
            ftxui::text("   "),
            btnCancel->Render(),
            ftxui::filler(),
        }));

        return vbox(std::move(rows)) | ftxui::border |
               size(ftxui::WIDTH, ftxui::EQUAL, 72) | ftxui::center;
    });

    return ftxui::CatchEvent(
        renderer, [dispatch, submitForm](ftxui::Event event) {
            if (event == ftxui::Event::Escape) {
                dispatch(State::NavigateToViewAction{State::ViewType::Tasks});
                return true;
            }
            return false;
        });
}

} // namespace Aquarium::UI::Views
