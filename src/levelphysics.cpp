#include "levelphysics.h"

#include <QByteArray>
#include <QHash>
#include <QPoint>
#include <QQueue>
#include <QSet>
#include <algorithm>
#include <functional>

namespace {

constexpr int kLongCrystalFallRows = 6;

bool isGem(QChar tile)
{
    // '*' — дополнительный Приз — остаётся в яме до захвата и не движется
    // физикой падения/опрокидывания.
    return tile == QLatin1Char('C') || tile == QLatin1Char('$')
            || tile == QLatin1Char('S');
}

bool isLongFallSupport(QChar tile)
{
    return tile == QLatin1Char('#') || tile == QLatin1Char('*');
}

class Simulator
{
public:
    enum TickResult {
        Stable,
        Changed,
        Dead,
        GraceStop
    };

    explicit Simulator(const QVector<QString> &map)
        : m_grid(map)
    {
        init();
    }

    bool isValid() const { return m_valid; }
    bool isDead() const { return m_dead; }
    bool isFinished() const { return m_finished; }
    int prizesLeft() const { return m_prizesLeft; }
    int playerX() const { return m_playerX; }
    int playerY() const { return m_playerY; }
    bool facingRight() const { return m_facingRight; }
    int rows() const { return m_rows; }
    int columns() const { return m_columns; }
    const QVector<QString> &grid() const { return m_grid; }

    QChar tileAt(int row, int col) const
    {
        if (!isInside(row, col))
            return QLatin1Char('#');
        return m_grid[row][col];
    }

    bool isLeftExit(int row, int col) const
    {
        return row == m_rows - 2 && col == 1 && tileAt(row, col) == QLatin1Char('X');
    }

    bool isRightExit(int row, int col) const
    {
        return row == m_rows - 2 && col == m_columns - 2
                && tileAt(row, col) == QLatin1Char('X');
    }

    // Модель одного вызова GameEngine::movePlayer вместе с последующим
    // ожиданием таймера физики до устойчивого состояния.
    bool performAction(const LevelAction &action)
    {
        if (!m_valid || m_dead || m_finished)
            return false;

        bool changed = false;
        if (action.kind == LevelAction::Dig) {
            changed = dig();
            if (!changed)
                return false;
            // GameEngine::dig сразу вызывает updateCrystals один раз,
            // а затем физику продолжают тики таймера.
            if (!m_dead && !m_finished)
                settle();
        } else {
            changed = movePlayer(action.dx, action.dy);
            if (!changed)
                return false;
            if (!m_dead && !m_finished)
                settle();
        }
        return true;
    }

    QByteArray stateKey() const
    {
        QByteArray key;
        key.reserve(m_rows * m_columns + 8);
        for (const QString &row : m_grid)
            key.append(row.toLatin1());
        key.append(static_cast<char>(m_playerX));
        key.append(static_cast<char>(m_playerY));
        key.append(static_cast<char>(m_facingRight ? 1 : 0));
        key.append(static_cast<char>(m_prizesLeft));
        return key;
    }

private:
    void init()
    {
        m_rows = m_grid.size();
        m_valid = m_rows >= 3;
        m_columns = m_valid ? m_grid.first().size() : 0;
        if (m_columns < 3)
            m_valid = false;
        int playerCount = 0;
        m_prizesLeft = 0;
        for (int row = 0; row < m_rows; ++row) {
            if (m_grid[row].size() != m_columns) {
                m_valid = false;
                continue;
            }
            for (int col = 0; col < m_columns; ++col) {
                if (m_grid[row][col] == QLatin1Char('P')) {
                    ++playerCount;
                    m_playerX = col;
                    m_playerY = row;
                } else if (m_grid[row][col] == QLatin1Char('$')) {
                    ++m_prizesLeft;
                }
            }
        }
        if (playerCount != 1)
            m_valid = false;
        if (!m_valid)
            return;

        // В GameEngine стартовая клетка после загрузки становится пустой.
        m_grid[m_playerY][m_playerX] = QLatin1Char('.');
        m_playerMovedSinceCrystalUpdate = false;
    }

    bool isInside(int row, int col) const
    {
        return row >= 0 && row < m_rows && col >= 0 && col < m_columns;
    }

    int cellKey(int row, int col) const
    {
        return row * m_columns + col;
    }

    bool isEmptyForGem(int row, int col) const
    {
        const QChar tile = tileAt(row, col);
        // Портальные безопасные клетки x/X не мешают падению Кристаллов.
        return (tile == QLatin1Char('.') || tile == QLatin1Char('x')
                || tile == QLatin1Char('X'))
                && !(row == m_playerY && col == m_playerX);
    }

    bool playerCanEnter(int row, int col) const
    {
        if (!isInside(row, col))
            return false;
        const QChar tile = tileAt(row, col);
        if (tile == QLatin1Char('B'))
            return false;
        return tile != QLatin1Char('#') && tile != QLatin1Char('C');
    }

    void moveFalling(int fromRow, int fromCol, int toRow, int toCol, QChar gem)
    {
        const int fromKey = cellKey(fromRow, fromCol);
        const int toKey = cellKey(toRow, toCol);
        const bool wasFalling = m_falling.contains(fromKey);
        m_falling.remove(fromKey);
        if (gem == QLatin1Char('C')) {
            m_falling.insert(toKey);
            m_fallDistance.insert(toKey, wasFalling
                    ? m_fallDistance.value(fromKey) + 1 : 1);
        } else {
            m_fallDistance.remove(toKey);
        }
    }

    void clearFalling(int row, int col)
    {
        const int key = cellKey(row, col);
        m_falling.remove(key);
        m_fallDistance.remove(key);
    }

    bool movePlayer(int dx, int dy)
    {
        const int nx = m_playerX + dx;
        const int ny = m_playerY + dy;

        // Левый портал на сгенерированном уровне возвращает на прошлую карту,
        // а не завершает текущую. Планировщик не считает такой уход решением.
        if (ny == m_rows - 2 && nx == 1 && tileAt(ny, nx) == QLatin1Char('X'))
            return false;

        const bool wasFacingRight = m_facingRight;
        if (dx != 0)
            m_facingRight = dx > 0;

        if (dy == 0 && dx != 0 && tileAt(ny, nx) == QLatin1Char('C')) {
            const int destinationX = nx + dx;
            if (tileAt(ny, destinationX) != QLatin1Char('.')
                    || (ny == m_playerY && destinationX == m_playerX))
                return m_facingRight != wasFacingRight;

            // Толкаем ровно один Кристалл на одну клетку, сохраняя
            // накопленную высоту падения для правила длинного падения.
            const int sourceKey = cellKey(ny, nx);
            const int destinationKey = cellKey(ny, destinationX);
            const bool wasFalling = m_falling.contains(sourceKey);
            const int fallDistance = m_fallDistance.take(sourceKey);
            m_falling.remove(sourceKey);
            if (wasFalling)
                m_falling.insert(destinationKey);
            else
                m_falling.remove(destinationKey);
            if (fallDistance > 0)
                m_fallDistance.insert(destinationKey, fallDistance);
            else
                m_fallDistance.remove(destinationKey);
            m_grid[ny][nx] = QLatin1Char('.');
            m_grid[ny][destinationX] = QLatin1Char('C');
        }

        if (!playerCanEnter(ny, nx))
            return m_facingRight != wasFacingRight;

        m_playerX = nx;
        m_playerY = ny;
        m_playerMovedSinceCrystalUpdate = true;

        const QChar entered = tileAt(ny, nx);
        if (entered == QLatin1Char('$')) {
            m_grid[ny][nx] = QLatin1Char('.');
            --m_prizesLeft;
        } else if (entered == QLatin1Char('S') || entered == QLatin1Char('*')) {
            m_grid[ny][nx] = QLatin1Char('.');
        }

        if (isRightExit(ny, nx) && m_prizesLeft == 0)
            m_finished = true;
        return true;
    }

    bool dig()
    {
        const int dx = m_facingRight ? 1 : -1;
        const int bx = m_playerX + dx;
        const int by = m_playerY + 1;
        const bool insidePerimeter = by > 0 && by < m_rows - 1
                && bx > 0 && bx < m_columns - 1;
        if (!insidePerimeter || tileAt(by, bx) != QLatin1Char('#'))
            return false;

        m_grid[by][bx] = QLatin1Char('.');
        // Немедленный вызов физики из GameEngine::dig.
        const TickResult result = tickCrystals();
        if (result == Dead)
            return true;
        return true;
    }

    void settle()
    {
        for (int iteration = 0; iteration < 1000 && !m_dead && !m_finished; ++iteration) {
            const TickResult result = tickCrystals();
            if (result == Stable)
                return;
            if (result == Dead)
                return;
            // GraceStop не двигает объекты: на следующем тике тот же
            // падающий Кристалл уже убьёт стоящего под ним Персонажа.
        }
        m_dead = true;
    }

    TickResult tickCrystals()
    {
        const bool playerMovedSinceLastUpdate = m_playerMovedSinceCrystalUpdate;
        m_playerMovedSinceCrystalUpdate = false;

        for (int row = m_rows - 2; row >= 1; --row) {
            for (int col = 1; col < m_columns - 1; ++col) {
                const QChar tile = m_grid[row][col];
                if (!isGem(tile))
                    continue;
                const QChar fallingGem = tile;
                const int sourceKey = cellKey(row, col);
                const bool wasFalling = fallingGem == QLatin1Char('C')
                        && m_falling.contains(sourceKey);

                if (wasFalling && col == m_playerX && m_playerY == row + 1) {
                    if (!playerMovedSinceLastUpdate) {
                        m_dead = true;
                        return Dead;
                    }
                    return GraceStop;
                }

                int chainTop = row;
                while (chainTop > 1 && isGem(tileAt(chainTop - 1, col)))
                    --chainTop;

                if (chainTop < row && isEmptyForGem(row + 1, col)) {
                    if (!playerMovedSinceLastUpdate && fallingGem == QLatin1Char('C')
                            && col == m_playerX && m_playerY - row >= 2) {
                        m_dead = true;
                        return Dead;
                    }
                    for (int sourceRow = row; sourceRow >= chainTop; --sourceRow) {
                        const int destinationRow = sourceRow + 1;
                        const QChar shiftedGem = m_grid[sourceRow][col];
                        moveFalling(sourceRow, col, destinationRow, col, shiftedGem);
                        m_grid[destinationRow][col] = shiftedGem;
                        m_grid[sourceRow][col] = QLatin1Char('.');
                    }
                    return Changed;
                }

                if (isEmptyForGem(row + 1, col)) {
                    if (!playerMovedSinceLastUpdate && fallingGem == QLatin1Char('C')
                            && col == m_playerX && m_playerY - row >= 2) {
                        m_dead = true;
                        return Dead;
                    }
                    m_grid[row][col] = QLatin1Char('.');
                    m_grid[row + 1][col] = fallingGem;
                    moveFalling(row, col, row + 1, col, fallingGem);
                    if (fallingGem == QLatin1Char('C') && row + 2 < m_rows
                            && isLongFallSupport(tileAt(row + 2, col))
                            && m_fallDistance.value(cellKey(row + 1, col))
                                    >= kLongCrystalFallRows) {
                        m_grid[row + 1][col] = QLatin1Char('*');
                        clearFalling(row + 1, col);
                    }
                    return Changed;
                }

                if (fallingGem == QLatin1Char('C')
                        && isLongFallSupport(tileAt(row + 1, col))
                        && m_fallDistance.value(sourceKey) >= kLongCrystalFallRows) {
                    m_grid[row][col] = QLatin1Char('*');
                    clearFalling(row, col);
                    return Changed;
                }

                if (!isGem(tileAt(row + 1, col))) {
                    clearFalling(row, col);
                    continue;
                }

                int tumbleDirection = 0;
                for (int direction : {1, -1}) {
                    if (isEmptyForGem(row, col + direction)
                            && isEmptyForGem(row + 1, col + direction)) {
                        tumbleDirection = direction;
                        break;
                    }
                }
                if (tumbleDirection == 0) {
                    clearFalling(row, col);
                    continue;
                }

                const QChar upperGem = m_grid[row][col];
                const QChar tumblingGem = m_grid[row + 1][col];
                const int upperDistBefore = m_fallDistance.value(cellKey(row, col), 0);
                const int lowerDistBefore = m_fallDistance.value(cellKey(row + 1, col), 0);
                clearFalling(row, col);
                clearFalling(row + 1, col);
                if (upperGem == QLatin1Char('C')) {
                    const int newUpperKey = cellKey(row + 1, col);
                    m_falling.insert(newUpperKey);
                    m_fallDistance.insert(newUpperKey, upperDistBefore + 1);
                }
                if (tumblingGem == QLatin1Char('C')) {
                    const int newLowerKey = cellKey(row + 1, col + tumbleDirection);
                    m_falling.insert(newLowerKey);
                    m_fallDistance.remove(newLowerKey);
                    if (lowerDistBefore > 0)
                        m_fallDistance.insert(newLowerKey, lowerDistBefore);
                }
                m_grid[row][col] = QLatin1Char('.');
                m_grid[row + 1][col + tumbleDirection] = tumblingGem;
                m_grid[row + 1][col] = upperGem;

                for (int sourceRow = row - 1; sourceRow >= chainTop; --sourceRow) {
                    const int destinationRow = sourceRow + 1;
                    const QChar shiftedGem = m_grid[sourceRow][col];
                    moveFalling(sourceRow, col, destinationRow, col, shiftedGem);
                    m_grid[destinationRow][col] = shiftedGem;
                    m_grid[sourceRow][col] = QLatin1Char('.');
                }
                return Changed;
            }
        }
        return Stable;
    }

    QVector<QString> m_grid;
    int m_rows = 0;
    int m_columns = 0;
    int m_playerX = 0;
    int m_playerY = 0;
    bool m_facingRight = true;
    bool m_playerMovedSinceCrystalUpdate = false;
    int m_prizesLeft = 0;
    bool m_dead = false;
    bool m_finished = false;
    bool m_valid = false;
    QSet<int> m_falling;
    QHash<int, int> m_fallDistance;
};

bool walkableCell(const Simulator &sim, int row, int col)
{
    if (row < 0 || row >= sim.rows() || col < 0 || col >= sim.columns())
        return false;
    const QChar tile = sim.tileAt(row, col);
    if (tile == QLatin1Char('#') || tile == QLatin1Char('C')
            || tile == QLatin1Char('B'))
        return false;
    return !sim.isLeftExit(row, col);
}

bool findWalkPath(const Simulator &sim,
                  const std::function<bool(int, int)> &isTarget,
                  QVector<LevelAction> *path)
{
    const int rows = sim.rows();
    const int cols = sim.columns();
    const int start = sim.playerY() * cols + sim.playerX();
    QVector<int> previous(rows * cols, -1);
    QVector<QPoint> parentStep(rows * cols);
    QQueue<int> queue;
    previous[start] = start;
    queue.enqueue(start);

    const int stepX[] = {1, -1, 0, 0};
    const int stepY[] = {0, 0, 1, -1};

    int target = -1;
    while (!queue.isEmpty()) {
        const int current = queue.dequeue();
        const int row = current / cols;
        const int col = current % cols;
        if (isTarget(row, col)) {
            target = current;
            break;
        }
        for (int index = 0; index < 4; ++index) {
            const int nr = row + stepY[index];
            const int nc = col + stepX[index];
            if (!walkableCell(sim, nr, nc))
                continue;
            const int next = nr * cols + nc;
            if (previous[next] >= 0)
                continue;
            previous[next] = current;
            parentStep[next] = QPoint(stepX[index], stepY[index]);
            queue.enqueue(next);
        }
    }
    if (target < 0)
        return false;

    QVector<LevelAction> reversed;
    int cursor = target;
    while (cursor != start) {
        const QPoint step = parentStep[cursor];
        reversed.append(LevelAction::move(step.x(), step.y()));
        cursor = previous[cursor];
    }
    std::reverse(reversed.begin(), reversed.end());
    if (path)
        *path = reversed;
    return true;
}

bool replayPath(Simulator &sim, const QVector<LevelAction> &path,
                QVector<LevelAction> *plan)
{
    for (const LevelAction &action : path) {
        if (sim.isFinished())
            break;
        if (!sim.performAction(action) || sim.isDead())
            return false;
        if (plan)
            plan->append(action);
    }
    return !sim.isDead();
}

struct FacingSearch
{
    QVector<int> previous;
    QVector<QPoint> action;
    QVector<char> visited;
};

FacingSearch searchReachableFacingStates(const Simulator &sim)
{
    const int rows = sim.rows();
    const int cols = sim.columns();
    const int stateCount = rows * cols * 2;
    FacingSearch result;
    result.previous.fill(-1, stateCount);
    result.action.resize(stateCount);
    result.visited.fill(0, stateCount);

    const auto stateId = [cols](int row, int col, bool facingRight) {
        return ((row * cols + col) * 2) + (facingRight ? 1 : 0);
    };
    const int start = stateId(sim.playerY(), sim.playerX(), sim.facingRight());
    result.previous[start] = start;
    result.visited[start] = 1;
    QQueue<int> queue;
    queue.enqueue(start);

    auto tryAdd = [&](int from, int row, int col, bool facingRight,
                      int dx, int dy) {
        const int id = stateId(row, col, facingRight);
        if (result.visited[id])
            return;
        result.visited[id] = 1;
        result.previous[id] = from;
        result.action[id] = QPoint(dx, dy);
        queue.enqueue(id);
    };

    while (!queue.isEmpty()) {
        const int current = queue.dequeue();
        const int facing = current % 2;
        const int cell = current / 2;
        const int row = cell / cols;
        const int col = cell % cols;
        const bool facingRight = facing != 0;

        // Горизонтальный шаг меняет направление даже при упоре в стену.
        for (int dx : {-1, 1}) {
            const int nx = col + dx;
            const int ny = row;
            if (nx >= 0 && nx < cols) {
                // Попытка войти в левый портал завершает текущий уровень.
                if (sim.isLeftExit(ny, nx))
                    continue;
                const QChar tile = sim.tileAt(ny, nx);
                if (tile == QLatin1Char('C'))
                    continue; // Толкание оставляем общему поиску по состояниям.
                if (tile == QLatin1Char('B')) {
                    tryAdd(current, row, col, dx > 0, dx, 0);
                    continue;
                }
                if (walkableCell(sim, ny, nx))
                    tryAdd(current, ny, nx, dx > 0, dx, 0);
                else
                    tryAdd(current, row, col, dx > 0, dx, 0);
            } else {
                tryAdd(current, row, col, dx > 0, dx, 0);
            }
        }
        // Вертикальный шаг направление не меняет и в стену не двигает.
        for (int dy : {-1, 1}) {
            const int ny = row + dy;
            if (walkableCell(sim, ny, col))
                tryAdd(current, ny, col, facingRight, 0, dy);
        }
    }
    return result;
}

QVector<LevelAction> pathToFacingState(const FacingSearch &search,
                                       int cols, int row, int col,
                                       bool facingRight)
{
    const auto stateId = [cols](int r, int c, bool right) {
        return ((r * cols + c) * 2) + (right ? 1 : 0);
    };
    QVector<LevelAction> reversed;
    int current = stateId(row, col, facingRight);
    const int start = [&]() {
        int id = current;
        while (search.previous[id] != id && search.previous[id] >= 0)
            id = search.previous[id];
        return id;
    }();
    while (current != start) {
        const QPoint step = search.action[current];
        reversed.append(LevelAction::move(step.x(), step.y()));
        current = search.previous[current];
    }
    std::reverse(reversed.begin(), reversed.end());
    return reversed;
}

bool finishReachable(const Simulator &sim)
{
    QVector<LevelAction> path;
    if (findWalkPath(sim, [&sim](int row, int col) {
            return sim.isRightExit(row, col);
        }, &path))
        return true;
    return false;
}

bool buildPrimaryPlan(const QVector<QString> &map,
                      QVector<LevelAction> *plan, QString *reason)
{
    Simulator sim(map);
    if (!sim.isValid()) {
        if (reason)
            *reason = QStringLiteral("не удалось загрузить карту в физическую модель");
        return false;
    }

    QVector<LevelAction> actions;
    for (int round = 0; round < 5000 && !sim.isFinished(); ++round) {
        // Сначала собираем все Призы, до которых можно дойти без толкания.
        QVector<LevelAction> path;
        const auto isPrize = [&sim](int row, int col) {
            return sim.tileAt(row, col) == QLatin1Char('$');
        };
        if (findWalkPath(sim, isPrize, &path)) {
            if (!replayPath(sim, path, &actions)) {
                if (reason)
                    *reason = QStringLiteral("быстрый маршрут нарушил физику");
                return false;
            }
            continue;
        }

        if (sim.prizesLeft() == 0) {
            const auto isExit = [&sim](int row, int col) {
                return sim.isRightExit(row, col);
            };
            if (findWalkPath(sim, isExit, &path)) {
                if (!replayPath(sim, path, &actions)) {
                    if (reason)
                        *reason = QStringLiteral("маршрут к выходу нарушил физику");
                    return false;
                }
                continue;
            }
        }

        // Нужно копание. Перебираем достижимые позиции с нужным направлением
        // взгляда и проверяем, что после копания открывается путь к цели.
        const FacingSearch search = searchReachableFacingStates(sim);
        bool dug = false;
        for (int row = 1; row < sim.rows() - 1 && !dug; ++row) {
            for (int col = 1; col < sim.columns() - 1 && !dug; ++col) {
                for (int facing = 0; facing < 2 && !dug; ++facing) {
                    const bool facingRight = facing != 0;
                    const int direction = facingRight ? 1 : -1;
                    const int targetCol = col + direction;
                    const int targetRow = row + 1;
                    if (targetRow <= 0 || targetRow >= sim.rows() - 1
                            || targetCol <= 0 || targetCol >= sim.columns() - 1)
                        continue;
                    if (sim.tileAt(targetRow, targetCol) != QLatin1Char('#'))
                        continue;
                    const auto stateId = [&sim](int r, int c, bool right) {
                        return ((r * sim.columns() + c) * 2) + (right ? 1 : 0);
                    };
                    if (!search.visited[stateId(row, col, facingRight)])
                        continue;

                    const QVector<LevelAction> approach =
                            pathToFacingState(search, sim.columns(), row, col, facingRight);
                    Simulator trial = sim;
                    if (!replayPath(trial, approach, nullptr))
                        continue;
                    const LevelAction digAction = LevelAction::dig();
                    if (!trial.performAction(digAction) || trial.isDead())
                        continue;

                    bool opensGoal = false;
                    if (findWalkPath(trial, [&trial](int r, int c) {
                            return trial.tileAt(r, c) == QLatin1Char('$');
                        }, nullptr)) {
                        opensGoal = true;
                    } else if (trial.prizesLeft() == 0 && finishReachable(trial)) {
                        opensGoal = true;
                    }
                    if (!opensGoal)
                        continue;

                    actions.append(approach);
                    actions.append(digAction);
                    sim = trial;
                    dug = true;
                }
            }
        }
        if (!dug) {
            if (reason)
                *reason = QStringLiteral("быстрый маршрут не нашёл способа открыть цель");
            return false;
        }
    }

    if (!sim.isFinished()) {
        if (reason)
            *reason = QStringLiteral("физический маршрут не дошёл до правого выхода");
        return false;
    }
    if (plan)
        *plan = actions;
    return true;
}

bool buildSearchPlan(const QVector<QString> &map,
                     QVector<LevelAction> *plan, QString *reason)
{
    Simulator start(map);
    if (!start.isValid()) {
        if (reason)
            *reason = QStringLiteral("не удалось загрузить карту в физическую модель");
        return false;
    }

    struct Node
    {
        Simulator state;
        int parent = -1;
        LevelAction action;
    };

    const int maxStates = 60000;
    QVector<Node> nodes;
    nodes.reserve(1024);
    nodes.append(Node{start, -1, LevelAction()});
    QSet<QByteArray> visited;
    visited.insert(start.stateKey());
    QQueue<int> queue;
    queue.enqueue(0);

    const LevelAction actions[] = {
        LevelAction::move(-1, 0),
        LevelAction::move(1, 0),
        LevelAction::move(0, -1),
        LevelAction::move(0, 1),
        LevelAction::dig()
    };

    while (!queue.isEmpty()) {
        const int index = queue.dequeue();
        const Simulator current = nodes[index].state;
        for (const LevelAction &action : actions) {
            Simulator next = current;
            if (!next.performAction(action) || next.isDead())
                continue;
            if (next.isFinished()) {
                QVector<LevelAction> reversed;
                reversed.append(action);
                int cursor = index;
                while (nodes[cursor].parent >= 0) {
                    reversed.append(nodes[cursor].action);
                    cursor = nodes[cursor].parent;
                }
                std::reverse(reversed.begin(), reversed.end());
                if (plan)
                    *plan = reversed;
                return true;
            }
            const QByteArray key = next.stateKey();
            if (visited.contains(key))
                continue;
            if (nodes.size() >= maxStates)
                continue;
            visited.insert(key);
            nodes.append(Node{next, index, action});
            queue.enqueue(nodes.size() - 1);
        }
        if (nodes.size() >= maxStates && queue.isEmpty())
            break;
    }

    if (reason)
        *reason = QStringLiteral("физический поиск не нашёл маршрут за %1 состояний")
                .arg(maxStates);
    return false;
}

int crystalCount(const Simulator &sim)
{
    int count = 0;
    for (int row = 0; row < sim.rows(); ++row)
        for (int col = 0; col < sim.columns(); ++col)
            count += sim.tileAt(row, col) == QLatin1Char('C');
    return count;
}

} // namespace

bool LevelPhysics::findCompletionPlan(const QVector<QString> &map,
                                      QVector<LevelAction> *plan,
                                      QString *reason)
{
    QVector<LevelAction> primaryPlan;
    QString primaryReason;
    if (buildPrimaryPlan(map, &primaryPlan, &primaryReason)) {
        if (verifyCompletionPlan(map, primaryPlan, nullptr)) {
            if (plan)
                *plan = primaryPlan;
            if (reason)
                reason->clear();
            return true;
        }
    }

    QVector<LevelAction> fallbackPlan;
    QString fallbackReason;
    if (buildSearchPlan(map, &fallbackPlan, &fallbackReason)
            && verifyCompletionPlan(map, fallbackPlan, nullptr)) {
        if (plan)
            *plan = fallbackPlan;
        if (reason)
            reason->clear();
        return true;
    }

    if (reason)
        *reason = QStringLiteral("нет физически выполнимого маршрута (%1; %2)")
                .arg(primaryReason, fallbackReason);
    return false;
}

bool LevelPhysics::verifyCompletionPlan(const QVector<QString> &map,
                                        const QVector<LevelAction> &plan,
                                        QString *reason)
{
    Simulator sim(map);
    if (!sim.isValid()) {
        if (reason)
            *reason = QStringLiteral("не удалось загрузить карту в физическую модель");
        return false;
    }
    for (const LevelAction &action : plan) {
        if (!sim.performAction(action) || sim.isDead()) {
            if (reason)
                *reason = QStringLiteral("действие плана нарушает правила или убивает Персонажа");
            return false;
        }
        if (sim.isFinished())
            break;
    }
    if (!sim.isFinished()) {
        if (reason)
            *reason = QStringLiteral("план не завершает уровень правым выходом");
        return false;
    }
    if (reason)
        reason->clear();
    return true;
}

bool LevelPhysics::verifyCrystalColumnsPushable(const QVector<QString> &map,
                                                QString *reason)
{
    Simulator base(map);
    if (!base.isValid()) {
        if (reason)
            *reason = QStringLiteral("не удалось загрузить карту для проверки колонн");
        return false;
    }

    struct Column
    {
        int col;
        int top;
        int bottom;
    };
    QVector<Column> columns;
    for (int col = 1; col < base.columns() - 1; ++col) {
        for (int row = 1; row < base.rows() - 1; ++row) {
            if (base.tileAt(row, col) != QLatin1Char('C')
                    || base.tileAt(row - 1, col) == QLatin1Char('C'))
                continue;
            int bottom = row;
            while (bottom + 1 < base.rows()
                   && base.tileAt(bottom + 1, col) == QLatin1Char('C'))
                ++bottom;
            if (bottom - row + 1 >= 3)
                columns.append(Column{col, row, bottom});
        }
    }

    for (const Column &column : columns) {
        bool pushed = false;
        for (int direction : {-1, 1}) {
            const int approachCol = column.col - direction;
            const int destinationCol = column.col + direction;
            if (approachCol <= 0 || destinationCol >= base.columns() - 1)
                continue;
            if (base.tileAt(column.bottom, destinationCol) != QLatin1Char('.'))
                continue;
            if (!walkableCell(base, column.bottom, approachCol))
                continue;

            Simulator sim = base;
            const int startCell = sim.playerY() * sim.columns() + sim.playerX();
            const int targetCell = column.bottom * sim.columns() + approachCol;
            // Ищем путь именно к клетке подхода, а не к любой другой цели.
            QVector<int> previous(sim.rows() * sim.columns(), -1);
            QVector<QPoint> parentStep(sim.rows() * sim.columns());
            QQueue<int> queue;
            previous[startCell] = startCell;
            queue.enqueue(startCell);
            const int stepX[] = {1, -1, 0, 0};
            const int stepY[] = {0, 0, 1, -1};
            while (!queue.isEmpty()) {
                const int current = queue.dequeue();
                if (current == targetCell)
                    break;
                const int row = current / sim.columns();
                const int col = current % sim.columns();
                for (int index = 0; index < 4; ++index) {
                    const int nr = row + stepY[index];
                    const int nc = col + stepX[index];
                    if (!walkableCell(sim, nr, nc))
                        continue;
                    const int next = nr * sim.columns() + nc;
                    if (previous[next] >= 0)
                        continue;
                    previous[next] = current;
                    parentStep[next] = QPoint(stepX[index], stepY[index]);
                    queue.enqueue(next);
                }
            }
            if (previous[targetCell] < 0)
                continue;
            QVector<LevelAction> reversed;
            int cursor = targetCell;
            while (cursor != startCell) {
                const QPoint step = parentStep[cursor];
                reversed.append(LevelAction::move(step.x(), step.y()));
                cursor = previous[cursor];
            }
            std::reverse(reversed.begin(), reversed.end());

            if (!replayPath(sim, reversed, nullptr))
                continue;
            if (!sim.performAction(LevelAction::move(direction, 0))
                    || sim.isDead())
                continue;
            const int before = crystalCount(sim);
            if (!sim.performAction(LevelAction::move(-direction, 0))
                    || sim.isDead())
                continue;
            const bool topCleared = sim.tileAt(column.top, column.col) == QLatin1Char('.')
                    && sim.tileAt(column.top + 1, column.col) == QLatin1Char('C')
                    && sim.tileAt(column.bottom, column.col) == QLatin1Char('C');
            if (topCleared && crystalCount(sim) == before) {
                pushed = true;
                break;
            }
        }
        if (!pushed) {
            if (reason)
                *reason = QStringLiteral("колонна Кристаллов в столбце %1 не толкается безопасно")
                        .arg(column.col);
            return false;
        }
    }
    if (reason)
        reason->clear();
    return true;
}
