#ifndef LEVELPHYSICS_H
#define LEVELPHYSICS_H

#include <QString>
#include <QVector>

// Одно действие Персонажа в физической модели уровня.
// Ожидание тиков физики не является действием: после каждого действия
// планировщик сам доводит падение и осыпание Кристаллов до устойчивого
// состояния, как это делает игровой таймер.
struct LevelAction
{
    enum Kind {
        Move,
        Dig
    };

    Kind kind = Move;
    int dx = 0;
    int dy = 0;

    static LevelAction move(int dx, int dy)
    {
        return LevelAction{Move, dx, dy};
    }

    static LevelAction dig()
    {
        return LevelAction{Dig, 0, 0};
    }
};

// Физическая проверка проходимости сгенерированного пейзажа.
// Модель повторяет правила GameEngine: ход, толкание Кристалла, копание,
// падение и осыпание Кристаллов/наград, гибель от падающего Кристалла,
// сбор обязательных Призов и переход в правый выход.
class LevelPhysics
{
public:
    // Ищет последовательность действий, которая реально проходит уровень.
    // Сначала используется быстрый маршрут по доступным клеткам с копанием,
    // затем — ограниченный поиск по состояниям, умеющий толкать Кристаллы.
    static bool findCompletionPlan(const QVector<QString> &map,
                                   QVector<LevelAction> *plan = nullptr,
                                   QString *reason = nullptr);

    // Повторно проигрывает готовый план и проверяет, что все действия
    // допустимы, Персонаж не погиб и правый выход действительно достигнут.
    static bool verifyCompletionPlan(const QVector<QString> &map,
                                     const QVector<LevelAction> &plan,
                                     QString *reason = nullptr);

    // Проверяет, что каждую высокую колонну Кристаллов можно толкнуть
    // за основание, после чего верхние Кристаллы безопасно падают.
    static bool verifyCrystalColumnsPushable(const QVector<QString> &map,
                                             QString *reason = nullptr);
};

#endif // LEVELPHYSICS_H
