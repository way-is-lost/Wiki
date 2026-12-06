#pragma once

#include "core/types.hpp"

#include <QLocale>
#include <QString>

#include <cstdint>

namespace wiki::ui {

[[nodiscard]] inline QString formatWithCommas(std::uint64_t value) {
    static const QLocale c_locale(QLocale::English, QLocale::UnitedStates);
    return c_locale.toString(static_cast<qulonglong>(value));
}

[[nodiscard]] inline QString formatCompactCount(std::uint32_t value) {
    if (value < 1000u) {
        return QString::number(value);
    }
    if (value < 100000u) {
        return QString::number(static_cast<double>(value) / 1000.0, 'f', 1) + QLatin1Char('k');
    }
    if (value < 1000000u) {
        return QString::number((value + 500u) / 1000u) + QLatin1Char('k');
    }
    return QString::number(static_cast<double>(value) / 1000000.0, 'f', 2) + QLatin1Char('M');
}

[[nodiscard]] inline QString humanStructuralClassName(core::StructuralClass cls) {
    switch (cls) {
        case core::StructuralClass::Normal:
            return QStringLiteral("Normal");
        case core::StructuralClass::Orphan:
            return QStringLiteral("Orphans");
        case core::StructuralClass::DeadEnd:
            return QStringLiteral("Dead ends");
        case core::StructuralClass::DeadEndOrphan:
            return QStringLiteral("Dead-end orphans");
        case core::StructuralClass::OrphanGroup:
            return QStringLiteral("Orphan groups");
        case core::StructuralClass::DisguisedDeadEnd:
            return QStringLiteral("Disguised dead ends");
        case core::StructuralClass::DisguisedDeadEndOrphan:
            return QStringLiteral("Disguised dead-end orphans");
    }
    return QStringLiteral("Unknown");
}

[[nodiscard]] inline QString humanStructuralClassSingular(core::StructuralClass cls) {
    switch (cls) {
        case core::StructuralClass::Normal:
            return QStringLiteral("Normal");
        case core::StructuralClass::Orphan:
            return QStringLiteral("Orphan");
        case core::StructuralClass::DeadEnd:
            return QStringLiteral("Dead end");
        case core::StructuralClass::DeadEndOrphan:
            return QStringLiteral("Dead-end orphan");
        case core::StructuralClass::OrphanGroup:
            return QStringLiteral("Orphan group");
        case core::StructuralClass::DisguisedDeadEnd:
            return QStringLiteral("Disguised dead end");
        case core::StructuralClass::DisguisedDeadEndOrphan:
            return QStringLiteral("Disguised dead-end orphan");
    }
    return QStringLiteral("Unknown");
}

[[nodiscard]] inline QString humanStructuralClassTooltip(core::StructuralClass cls) {
    switch (cls) {
        case core::StructuralClass::Normal:
            return QStringLiteral(
                "Main-network articles with at least one incoming link and one outgoing link.");
        case core::StructuralClass::Orphan:
            return QStringLiteral(
                "Articles with outgoing links that no other article links to.");
        case core::StructuralClass::DeadEnd:
            return QStringLiteral(
                "Articles reachable from other pages that contain zero valid outgoing links.");
        case core::StructuralClass::DeadEndOrphan:
            return QStringLiteral(
                "Completely isolated articles with zero incoming and zero outgoing links.");
        case core::StructuralClass::OrphanGroup:
            return QStringLiteral(
                "Connected multi-article islands with no incoming links from the rest of the network.");
        case core::StructuralClass::DisguisedDeadEnd:
            return QStringLiteral(
                "Reachable articles whose raw links all resolve back to themselves.");
        case core::StructuralClass::DisguisedDeadEndOrphan:
            return QStringLiteral(
                "Unlinked articles whose raw links all resolve back to themselves.");
    }
    return {};
}

}  // namespace wiki::ui
