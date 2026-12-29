#include "../src/gameengine.h"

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

} // namespace

class TestCrystalRules : public QObject
{
    Q_OBJECT

private slots:
    void crystalFallsThroughPortalCells();
    void dugHoleTurnsCrystalIntoPrize();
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

QTEST_GUILESS_MAIN(TestCrystalRules)
#include "test_crystal_rules.moc"