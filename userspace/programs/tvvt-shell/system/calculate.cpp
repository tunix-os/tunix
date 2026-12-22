// SPDX-License-Identifier: GPL-2.0-or-later
// Copyright (c) 2026 Tunix contributors

#include "calculate.hpp"

#include <QList>
#include <cmath>
#include <numbers>

namespace tunix::search {
namespace {
// Use an operator stack instead of recursing over pasted input. Exponentiation
// associates to the right and binds more tightly than a unary minus.
enum Op { Open, Plus, Minus, Times, Divide, Mod, Negate, Power };

int precedence(Op op) {
    switch (op) {
    case Open:
        return 0;
    case Plus:
    case Minus:
        return 1;
    case Times:
    case Divide:
    case Mod:
        return 2;
    case Negate:
        return 3;
    case Power:
        return 4;
    }
    return 0;
}

bool digit(QChar c) {
    return c >= u'0' && c <= u'9';
}
}

QString calculate(QStringView input) {
    QList<double> numbers;
    QList<Op> operators;
    auto reduce = [&] {
        auto op = operators.takeLast();
        if (numbers.empty() || op == Open)
            return false;
        if (op == Negate) {
            numbers.last() = -numbers.last();
            return true;
        }
        if (numbers.size() < 2)
            return false;
        double b = numbers.takeLast();
        double& a = numbers.last();
        switch (op) {
        case Plus:
            a += b;
            break;
        case Minus:
            a -= b;
            break;
        case Times:
            a *= b;
            break;
        case Divide:
            if (!b)
                return false;
            a /= b;
            break;
        case Mod:
            if (!b)
                return false;
            a = std::fmod(a, b);
            break;
        case Power:
            a = std::pow(a, b);
            break;
        default:
            return false;
        }
        return std::isfinite(a);
    };

    bool needNumber = true;
    for (qsizetype i = 0; i < input.size();) {
        QChar c = input[i++];
        if (c.isSpace())
            continue;
        if (needNumber) {
            if (c == u'(' || c == u'+' || c == u'-') {
                if (c != u'+')
                    operators.append(c == u'(' ? Open : Negate);
                continue;
            }
            if (c == u'p' && i < input.size() && input[i] == u'i') {
                ++i;
                numbers.append(std::numbers::pi);
            } else if (c == u'e') {
                numbers.append(std::numbers::e);
            } else {
                if (!digit(c) && c != u'.')
                    return {};
                qsizetype start = i - 1;
                while (i < input.size() && (digit(input[i]) || input[i] == u'.'))
                    ++i;
                if (i < input.size() && input[i].toLower() == u'e') {
                    ++i;
                    if (i < input.size() && (input[i] == u'-' || input[i] == u'+'))
                        ++i;
                    while (i < input.size() && digit(input[i]))
                        ++i;
                }
                bool ok;
                double number = input.sliced(start, i - start).toDouble(&ok);
                if (!ok || !std::isfinite(number))
                    return {};
                numbers.append(number);
            }
            needNumber = false;
            continue;
        }

        if (c == u')') {
            while (!operators.empty() && operators.last() != Open)
                if (!reduce())
                    return {};
            if (operators.empty())
                return {};
            operators.removeLast();
            continue;
        }
        Op op;
        switch (c.unicode()) {
        case '+':
            op = Plus;
            break;
        case '-':
            op = Minus;
            break;
        case '*':
            op = Times;
            break;
        case '/':
            op = Divide;
            break;
        case '%':
            op = Mod;
            break;
        case '^':
            op = Power;
            break;
        default:
            return {};
        }
        while (!operators.empty() &&
               (precedence(operators.last()) > precedence(op) ||
                (op != Power && precedence(operators.last()) == precedence(op))))
            if (!reduce())
                return {};
        operators.append(op);
        needNumber = true;
    }
    if (needNumber)
        return {};
    while (!operators.empty())
        if (!reduce())
            return {};
    return numbers.size() == 1 ? QString::number(numbers[0], 'g', 15) : QString();
}
} // namespace tunix::search
