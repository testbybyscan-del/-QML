#include "../src/gameengine.h"

#include <QQmlComponent>
#include <QQmlEngine>
#include <algorithm>
#include <QTimer>
#include <QtTest>

namespace {

QVariantList rowsToVariant(const QStringList &rows)
{
    QVariantList level;
    for (const QString &row : rows)
        level.append(row);
    QVariantList authoredLevels;
    authoredLevels.append(QVariant::fromValue(level));
    return authoredLevels;
}

QString typeAt(GameEngine &engine, int row, int column)
{
    const int flat = row * engine.columns() + column;
    return engine.tilesModel()
            ->data(engine.tilesModel()->index(flat), TileModel::TypeRole)
            .toString();
}

QStringList loadQmlLevel(QQmlEngine &qmlEngine, const QString &url)
{
    QQmlComponent component(&qmlEngine, QUrl(url));
    if (component.isError())
        return {};
    QObject *level = component.create();
    if (!level)
        return {};
    QStringList rows;
    for (const QVariant &row : level->property("rows").toList())
        rows.append(row.toString());
    delete level;
    return rows;
}

// Маршрут Персонажа от старта к цели по проходимым клеткам; портальные
// клетки-выходы исключены: вход в них сменил бы уровень.
QVector<QPoint> walkRoute(const QStringList &rows, QPoint start, QPoint target)
{
    const int rowsCount = rows.size();
    const int cols = rows.first().size();
    QVector<int> previous(rowsCount * cols, -1);
    QVector<int> queue;
    const QPoint directions[] = {{1, 0}, {-1, 0}, {0, 1}, {0, -1}};
    queue.push_back(start.y() * cols + start.x());
    previous[start.y() * cols + start.x()] = start.y() * cols + start.x();
    for (int head = 0; head < queue.size(); ++head) {
        const int current = queue[head];
        const int row = current / cols;
        const int column = current % cols;
        if (row == target.y() && column == target.x())
            break;
        for (const QPoint &step : directions) {
            const int nr = row + step.y();
            const int nc = column + step.x();
            if (nr <= 0 || nr >= rowsCount - 1 || nc <= 0 || nc >= cols - 1)
                continue;
            const QChar tile = rows[nr][nc];
            const bool portalExit = (nr == rowsCount - 2
                    && (nc == 1 || nc == cols - 2) && tile == QLatin1Char('X'));
            const bool walkable = tile != QLatin1Char('#')
                    && tile != QLatin1Char('C')
                    && tile != QLatin1Char('B')
                    && !portalExit;
            if (!walkable)
                continue;
            if (previous[nr * cols + nc] >= 0)
                continue;
            previous[nr * cols + nc] = current;
            queue.push_back(nr * cols + nc);
        }
    }
    if (previous[target.y() * cols + target.x()] < 0)
        return {};
    QVector<QPoint> reversed;
    int cursor = target.y() * cols + target.x();
    while (cursor != start.y() * cols + start.x()) {
        reversed.append(QPoint(cursor % cols, cursor / cols));
        cursor = previous[cursor];
    }
    std::reverse(reversed.begin(), reversed.end());
    return reversed;
}

} // namespace

class TestCrystalRules : public QObject
{
    Q_OBJECT

private slots:
    void crystalFallsThroughPortalCells();
    void dugHoleTurnsCrystalIntoPrize();
    void levelFourDugHoleTurnsCrystalIntoPrize();
    void dugTimerSurvivesSaveLoad();
};

// Портальные безопасные клетки x/X не должны удерживать Кристалл:
// он проходит их насквозь и садится на пол (уровень 4, коридор у входа).
void TestCrystalRules::crystalFallsThroughPortalCells()
{
    GameEngine engine;
    const QStringList rows{
        QStringLiteral("#########"),
        QStringLiteral("#.......#"),
        QStringLiteral("#.C.....#"),
        QStringLiteral("#P......#"),
        QStringLiteral("#Xx.....#"),
        QStringLiteral("#########"),
    };
    engine.initializeLevels(rowsToVariant(rows));

    for (int step = 0; step < 3; ++step)
        engine.updateCrystals();

    QCOMPARE(typeAt(engine, 4, 2), QStringLiteral("crystal"));
    QCOMPARE(typeAt(engine, 2, 2), QStringLiteral("empty"));
}

// Кристалл, оставшийся в выкопанной клетке, по срабатыванию таймера
// восстановления Кирпича превращается в дополнительный Приз; захват Приза
// запускает новый таймер, после чего клетка снова становится Кирпичом.
void TestCrystalRules::dugHoleTurnsCrystalIntoPrize()
{
    GameEngine engine;
    const QStringList rows{
        QStringLiteral("#########"),
        QStringLiteral("#.......#"),
        QStringLiteral("#..C....#"),
        QStringLiteral("#.P.....#"),
        QStringLiteral("#..#...X#"),
        QStringLiteral("#########"),
    };
    engine.initializeLevels(rowsToVariant(rows));

    // Копание вниз-вбок открывает клетку (4, 3); Кристалл падает в яму.
    engine.dig();
    QCOMPARE(typeAt(engine, 4, 3), QStringLiteral("dug"));
    engine.updateCrystals();
    engine.updateCrystals();
    QCOMPARE(typeAt(engine, 4, 3), QStringLiteral("crystal"));

    // Таймер восстановления срабатывает: Кристалл в яме становится Призом.
    QTimer *dugTimer = engine.findChild<QTimer *>();
    QVERIFY(dugTimer);
    dugTimer->start(0);
    QTest::qWait(50);
    QCOMPARE(typeAt(engine, 4, 3), QStringLiteral("bonusPrize"));

    // Персонаж забирает Приз: кристалл исчезает, яма сохраняет метку dug
    // до восстановления Кирпича; захват запускает новый таймер.
    engine.movePlayer(0, 1);
    engine.movePlayer(1, 0);
    QCOMPARE(typeAt(engine, 4, 3), QStringLiteral("dug"));
    engine.movePlayer(0, -1);

    dugTimer = engine.findChild<QTimer *>();
    QVERIFY(dugTimer);
    dugTimer->start(0);
    QTest::qWait(50);
    QCOMPARE(typeAt(engine, 4, 3), QStringLiteral("brick"));
}

// Уровень 4: кристалл, упавший в выкопанную клетку, по срабатыванию таймера
// превращается в бонусный Приз.
void TestCrystalRules::levelFourDugHoleTurnsCrystalIntoPrize()
{
    QQmlEngine qmlEngine;
    const QStringList rows = loadQmlLevel(qmlEngine, QStringLiteral("qrc:/levels/Level4.qml"));
    QVERIFY(!rows.isEmpty());

    GameEngine engine;
    engine.initializeLevels(rowsToVariant(rows));

    int startRow = -1;
    int startCol = -1;
    for (int row = 0; row < rows.size() && startRow < 0; ++row) {
        const int column = rows[row].indexOf(QLatin1Char('P'));
        if (column >= 0) {
            startRow = row;
            startCol = column;
        }
    }
    QVERIFY(startRow >= 0);
    const QPoint target(2, 3); // строка 3, столбец 2: копаем (4,3) под кристаллом (3,3)
    const QVector<QPoint> route = walkRoute(rows, QPoint(startCol, startRow), target);
    QVERIFY2(!route.isEmpty(), "маршрут к точке копания не найден");
    for (const QPoint &point : route) {
        engine.movePlayer(point.x() - engine.playerX(), point.y() - engine.playerY());
        QCOMPARE(QPoint(engine.playerX(), engine.playerY()), point);
    }
    engine.movePlayer(-1, 0);
    engine.movePlayer(1, 0); // направление вправо: копаем (4, 3)

    engine.dig();
    // dig() сразу вызывает updateCrystals: кристалл падает в яму в этом же действии.
    QCOMPARE(typeAt(engine, 4, 3), QStringLiteral("crystal"));
    QCOMPARE(typeAt(engine, 3, 3), QStringLiteral("empty"));

    QTimer *dugTimer = engine.findChild<QTimer *>();
    QVERIFY(dugTimer);
    dugTimer->start(0);
    QTest::qWait(50);
    QCOMPARE(typeAt(engine, 4, 3), QStringLiteral("bonusPrize"));
}

// Таймер выкопанной клетки переживает запись/чтение сохранения: после
// loadGame кристалл в яме по-прежнему превращается в бонусный Приз.
void TestCrystalRules::dugTimerSurvivesSaveLoad()
{
    GameEngine engine;
    const QStringList rows{
        QStringLiteral("#########"),
        QStringLiteral("#.......#"),
        QStringLiteral("#..C....#"),
        QStringLiteral("#.P.....#"),
        QStringLiteral("#..#...X#"),
        QStringLiteral("#########"),
    };
    engine.initializeLevels(rowsToVariant(rows));
    engine.dig();
    QCOMPARE(typeAt(engine, 4, 3), QStringLiteral("dug"));
    engine.updateCrystals();
    engine.updateCrystals();
    QCOMPARE(typeAt(engine, 4, 3), QStringLiteral("crystal"));

    const QString path = QDir::tempPath() + QStringLiteral("/boulderdash-test-save.dat");
    QVERIFY(engine.saveGame(path));
    QVERIFY(engine.loadGame(path));
    QTest::qWait(10); // deleteLater старых таймеров выполняется в цикле событий

    const QList<QTimer *> timers = engine.findChildren<QTimer *>();
    QCOMPARE(timers.size(), 1);
    timers.first()->start(0);
    QTest::qWait(50);
    QCOMPARE(typeAt(engine, 4, 3), QStringLiteral("bonusPrize"));
    QFile::remove(path);
}

QTEST_GUILESS_MAIN(TestCrystalRules)
#include "test_crystal_rules.moc"