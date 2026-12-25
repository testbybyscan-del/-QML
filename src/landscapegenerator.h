#ifndef LANDSCAPEGENERATOR_H
#define LANDSCAPEGENERATOR_H

#include <QString>
#include <QVector>
#include <QtGlobal>

// Создаёт карту отдельно от игрового движка. Такое разделение позволяет
// проверять правила генерации и читать алгоритм, не смешивая его с движением.
class LandscapeGenerator
{
public:
    static constexpr int kMinDifficulty = 1;
    static constexpr int kMaxDifficulty = 50;

    // Одинаковый seed, сложность и та же версия алгоритма дают одинаковую карту.
    // Сложность начинается с 1; большие значения требуют больше препятствий
    // и предметов. При ошибке возвращается пустой вектор, а причина
    // записывается в error.
    static QVector<QString> generate(quint32 seed, QString *error = nullptr);
    static QVector<QString> generate(quint32 seed, int difficulty,
                                     QString *error = nullptr);
};

#endif // LANDSCAPEGENERATOR_H
