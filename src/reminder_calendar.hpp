#pragma once
#include <loom_ai/reminder_calendar.hpp>
#include <QTimeZone>
#include <ccronexpr.h>

class ReminderCalendar final {
public:
    explicit ReminderCalendar(loom_ai::ports::ReminderCalendarRule rule);
    const loom_ai::ports::ReminderCalendarRule& rule() const { return rule_; }
    qint64 next(qint64 utcMs) const { return occurrence(utcMs, true); }
    qint64 latest(qint64 utcMs) const { return occurrence(utcMs, false); }

private:
    qint64 occurrence(qint64 utcMs, bool forward) const;
    loom_ai::ports::ReminderCalendarRule rule_;
    QTimeZone zone_;
    cron_expr fields_{};
    bool eitherDay_ = false;
    QVector<int> minutes_;
};
