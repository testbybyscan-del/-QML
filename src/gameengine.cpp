#include "gameengine.h"
#include "landscapegenerator.h"
#include <QtMath>
#include <QDebug>
#include <QSettings>
#include <QFile>
#include <QDir>
#include <QStandardPaths>
#include <QDataStream>
#include <QDateTime>
#include <QFileInfo>

namespace {
// Минимальная суммарная высота непрерывного ступенчатого падения, после
// которой Кристалл на постоянной кирпичной опоре становится бонусным Призом.
constexpr int kLongCrystalFallRows = 6;

QString physicsLogPath()
{
#ifdef BOULDERDASH_LOG_DIR
    const QString repoDir = QStringLiteral(BOULDERDASH_LOG_DIR);
    if (QDir(repoDir).exists())
        return QDir(repoDir).filePath(QStringLiteral("boulderdash-physics.log"));
#endif
    const QString dir = QStandardPaths::writableLocation(QStandardPaths::AppDataLocation);
    if (dir.isEmpty())
        return {};
    return QDir(dir).filePath(QStringLiteral("boulderdash-physics.log"));
}

// Журнал физических событий: пишется в файл AppDataLocation и в stderr,
// чтобы разбирать редкие сбои физики по реальному воспроизведению.
void physicsLog(const QString &message)
{
    const QString line = QDateTime::currentDateTime().toString(QStringLiteral("hh:mm:ss.zzz"))
            + QLatin1Char(' ') + message;
    qInfo().noquote() << QStringLiteral("[physics]") << line;
    const QString path = physicsLogPath();
    if (path.isEmpty())
        return;
    QDir().mkpath(QFileInfo(path).absolutePath());
    QFile file(path);
    if (file.open(QIODevice::Append | QIODevice::Text)) {
        file.write(line.toUtf8());
        file.write("\n");
    }
}
}

GameEngine::GameEngine(QObject *parent) : QObject(parent)
{
    QSettings settings;
    m_highScore = qMax(0, settings.value(QStringLiteral("highScore"), 0).toInt());
    physicsLog(QStringLiteral("engine created, log=%1").arg(physicsLogPath()));
}

void GameEngine::setPaused(bool paused)
{
    if (m_paused == paused) return;
    m_paused = paused;
    if (paused) {
        for (auto it = m_dugTileTimers.cbegin(); it != m_dugTileTimers.cend(); ++it) {
            if (it.value()->isActive()) {
                m_pausedDugRemaining.insert(it.key(), qMax(1, it.value()->remainingTime()));
                it.value()->stop();
            }
        }
        physicsLog(QStringLiteral("pause: stopped dug timers=%1").arg(m_pausedDugRemaining.size()));
    } else {
        for (auto it = m_pausedDugRemaining.cbegin(); it != m_pausedDugRemaining.cend(); ++it) {
            if (auto *timer = m_dugTileTimers.value(it.key(), nullptr))
                timer->start(it.value());
        }
        physicsLog(QStringLiteral("resume: restarted dug timers=%1").arg(m_pausedDugRemaining.size()));
        m_pausedDugRemaining.clear();
    }
    emit pausedChanged();
}

void GameEngine::addScore(int points)
{
    if (points <= 0)
        return;

    m_score += points;
    if (m_score > m_highScore) {
        m_highScore = m_score;
        QSettings settings;
        settings.setValue(QStringLiteral("highScore"), m_highScore);
    }
    emit scoreChanged();
}

void GameEngine::initializeLevels(const QVariantList &authoredLevels)
{
    QVector<QVector<QString>> levels;
    levels.reserve(authoredLevels.size());

    for (const QVariant &levelValue : authoredLevels) {
        const QVariantList rows = levelValue.toList();
        if (rows.isEmpty()) {
            qWarning() << "Авторский QML-уровень не содержит строк";
            return;
        }

        QVector<QString> levelRows;
        levelRows.reserve(rows.size());
        int expectedWidth = -1;
        int playerCount = 0;
        int exitCount = 0;
        for (const QVariant &rowValue : rows) {
            const QString row = rowValue.toString();
            if (row.isEmpty() || (expectedWidth >= 0 && row.size() != expectedWidth)) {
                qWarning() << "Строки авторского QML-уровня должны иметь"
                              " одинаковую ненулевую ширину";
                return;
            }
            const QString validTiles = QStringLiteral("#.$PXCxSH-EKB*");
            for (QChar tile : row) {
                if (!validTiles.contains(tile)) {
                    qWarning() << "Неизвестный символ карты в QML-уровне:" << tile;
                    return;
                }
            }
            expectedWidth = row.size();
            playerCount += row.count(QLatin1Char('P'));
            exitCount += row.count(QLatin1Char('X'));
            levelRows.append(row);
        }
        if (playerCount != 1) {
            qWarning() << "В каждом авторском QML-уровне должна быть ровно"
                          " одна стартовая позиция P";
            return;
        }
        if (exitCount == 0) {
            qWarning() << "В каждом авторском QML-уровне должен быть хотя бы один выход X";
            return;
        }
        levels.append(levelRows);
    }

    if (levels.isEmpty()) {
        qWarning() << "GameEngine получил пустой список авторских QML-уровней";
        return;
    }

    // Ручные QML-карты передаются первыми. Сгенерированные уровни затем
    // добавляются в этот же список и используют общую загрузку и снимки.
    m_levels = levels;
    m_levelDifficulties.clear();
    m_levelDifficulties.resize(levels.size());
    m_authoredLevelCount = levels.size();
    if (m_hasKey) {
        m_hasKey = false;
        emit hasKeyChanged();
    }
    m_keyRequiredNotice = false;
    m_keyCollectedNotice = false;
    m_safeOpenedNotice = false;
    m_keyNoticeShownForVisit = false;
    m_nearLockedSafe = false;
    m_levelSnapshots.clear();
    m_levelSnapshots.resize(m_levels.size());
    m_currentLevel = 1;
    m_firstPlayableLevel = 1;
    m_playerMovedSinceCrystalUpdate = false;
    loadLevel();
}

void GameEngine::restartGame()
{
    startAtLevel(1);
}

bool GameEngine::startAtLevel(int level)
{
    if (level < 1 || level > 50 || m_authoredLevelCount <= 0 || m_levels.isEmpty())
        return false;

    // Сначала готовим весь маршрут, чтобы отказ генерации не затронул
    // текущую сессию. Авторские карты всегда имеют приоритет.
    auto levels = m_levels;
    auto difficulties = m_levelDifficulties;
    levels.resize(m_authoredLevelCount);
    difficulties.resize(m_authoredLevelCount);
    int seed = 0;
    while (levels.size() < level) {
        QString error;
        // Сгенерированные уровни образуют собственную строгую шкалу:
        // первая созданная карта имеет сложность 1, каждая следующая — на 1 выше.
        const int difficulty = difficulties.size() - m_authoredLevelCount + 1;
        const auto generated = LandscapeGenerator::generate(
                static_cast<quint32>(++seed), difficulty, &error);
        if (generated.isEmpty()) {
            qWarning() << "Landscape generation failed:" << error;
            return false;
        }
        levels.append(generated);
        difficulties.append(difficulty);
    }

    m_levels = levels;
    m_levelDifficulties = difficulties;
    m_levelSnapshots.clear();
    m_levelSnapshots.resize(m_levels.size());
    m_currentLevel = level;
    m_firstPlayableLevel = level;
    m_landscapeSeed = seed;
    m_score = 0;
    m_prizesLeft = 0;
    m_lives = 3;
    if (m_hasKey) {
        m_hasKey = false;
        emit hasKeyChanged();
    }
    m_gameOver = false;
    m_levelComplete = false;
    m_keyRequiredNotice = false;
    m_keyCollectedNotice = false;
    m_safeOpenedNotice = false;
    m_keyNoticeShownForVisit = false;
    m_nearLockedSafe = false;
    m_playerState = "idle";
    m_playerFacingRight = true;
    m_playerMovedSinceCrystalUpdate = false;
    m_fallingCrystalCells.clear();
    m_crystalFallDistance.clear();
    m_pitPrizeDugCellByPosition.clear();
    loadLevel();
    return true;
}

void GameEngine::dismissKeyRequiredNotice()
{
    if (!m_keyRequiredNotice)
        return;
    m_keyRequiredNotice = false;
    emit statusChanged();
}

void GameEngine::dismissKeyCollectedNotice()
{
    if (!m_keyCollectedNotice)
        return;
    m_keyCollectedNotice = false;
    emit statusChanged();
}

void GameEngine::dismissSafeOpenedNotice()
{
    if (!m_safeOpenedNotice)
        return;
    m_safeOpenedNotice = false;
    emit statusChanged();
}

bool GameEngine::hasActiveNotice() const
{
    return m_keyRequiredNotice || m_keyCollectedNotice || m_safeOpenedNotice;
}

void GameEngine::loadLevel()
{
    for (QTimer *timer : m_dugTileTimers) {
        timer->stop();
        timer->deleteLater();
    }
    m_dugTileTimers.clear();
    m_pausedDugRemaining.clear();
    m_fallingCrystalCells.clear();
    m_crystalFallDistance.clear();
    m_keyNoticeShownForVisit = false;
    m_keyCollectedNotice = false;
    m_safeOpenedNotice = false;

    const QVector<QString> &level = m_levels.at(m_currentLevel - 1);
    // После загрузки из сохранения снимки уровней отсутствуют: используем пустой.
    const LevelSnapshot emptySnapshot;
    const LevelSnapshot &snapshot = m_currentLevel - 1 < m_levelSnapshots.size()
                                        ? m_levelSnapshots.at(m_currentLevel - 1)
                                        : emptySnapshot;
    const bool restoringSnapshot = snapshot.valid;
    m_rows = level.size();
    m_columns = level.isEmpty() ? 0 : level.first().size();
    m_grid = restoringSnapshot ? snapshot.grid : level;
    if (restoringSnapshot) {
        m_playerX = snapshot.playerX;
        m_playerY = snapshot.playerY;
        m_pitPrizeDugCellByPosition = snapshot.pitPrizeDugCellByPosition;
        restoreDugTimers(snapshot.dugTimerRemaining);
    } else {
        m_pitPrizeDugCellByPosition.clear();
    }
    m_prizesLeft = 0;
    m_fallingCrystalCells.clear();
    m_crystalFallDistance.clear();

    QVector<TileModel::Tile> tiles;
    QVector<EnemyModel::Enemy> enemies;

    for (int r = 0; r < m_rows; ++r) {
        for (int c = 0; c < m_columns; ++c) {
            QChar ch = m_grid[r][c];
            QString type;
            switch (ch.unicode()) {
            case '#': type = "brick"; break;
            case 'X': type = "exit"; break;
            case 'x': type = "empty"; break;
            case 'B': type = "safe"; break;
            case 'K': type = "key"; break;
            case 'H': type = "ladder"; break;
            case '-': type = "rope"; break;
            case '$':
                type = "gold";
                ++m_prizesLeft;
                break;
            case 'S': type = "superPrize"; break;
            case '*': type = "bonusPrize"; break;
            case 'P':
                if (!restoringSnapshot) {
                    m_playerX = c;
                    m_playerY = r;
                    m_grid[r][c] = '.';
                }
                type = "empty";
                break;
            case 'C': type = "crystal"; break;
            case 'E':
                enemies.append({c, r, "run", true});
                type = "empty";
                break;
            default:
                type = "empty";
            }
            tiles.append({r, c, type});
        }
    }
    m_tilesModel.setTiles(tiles);
    m_enemiesModel.setEnemies(enemies);
    m_levelComplete = m_prizesLeft == 0;
    m_nearLockedSafe = !m_hasKey && isAdjacentToLockedSafe(m_playerY, m_playerX);
    m_keyRequiredNotice = m_nearLockedSafe;
    m_keyNoticeShownForVisit = m_keyRequiredNotice;

    emit levelChanged();
    emit playerPositionChanged();
    emit playerStateChanged();
    emit scoreChanged();
    emit statusChanged();
    m_playerMovedSinceCrystalUpdate = false;
}

QChar GameEngine::tileAt(int row, int col) const
{
    if (row < 0 || row >= m_rows || col < 0 || col >= m_columns) return '#';
    return m_grid[row][col];
}

void GameEngine::setTileAt(int row, int col, QChar ch)
{
    if (row < 0 || row >= m_rows || col < 0 || col >= m_columns) return;
    m_grid[row][col] = ch;
}

bool GameEngine::playerCanEnter(int row, int col) const
{
    if (row < 0 || row >= m_rows || col < 0 || col >= m_columns)
        return false;

    QChar ch = tileAt(row, col);
    if (ch == QLatin1Char('B') && !m_hasKey)
        return false;
    return ch != '#' && ch != 'C';
}

bool GameEngine::isAdjacentToLockedSafe(int row, int col) const
{
    if (m_hasKey)
        return false;

    return tileAt(row - 1, col) == 'B' || tileAt(row + 1, col) == 'B'
            || tileAt(row, col - 1) == 'B' || tileAt(row, col + 1) == 'B';
}

void GameEngine::generateNextLandscape()
{
    if (m_paused || m_gameOver || hasActiveNotice())
        return;

    // Seed скрыт от игрока и увеличивается при каждой попытке генерации.
    // Если все кандидаты будут отклонены, повторный вход в выход запустит
    // новую воспроизводимую попытку с другим seed.
    const int nextSeed = m_landscapeSeed + 1;
    m_landscapeSeed = nextSeed;
    QString error;
    // При каждом переходе в правый выход создаётся новый созданный уровень.
    // Его сложность определяется числом уже созданных сгенерированных карт,
    // а не номером seed; возврат на сохранённую карту ничего не пересоздаёт.
    const int generatedCount = m_levels.size() - m_authoredLevelCount;
    const int difficulty = qBound(LandscapeGenerator::kMinDifficulty,
                                  generatedCount + 1, LandscapeGenerator::kMaxDifficulty);
    const QVector<QString> generated = LandscapeGenerator::generate(
            static_cast<quint32>(nextSeed), difficulty, &error);
    if (generated.isEmpty()) {
        // Если правила генератора не смогли собрать корректную карту,
        // текущий уровень и позиция игрока остаются без изменений.
        qWarning() << "Landscape generation failed:" << error;
        return;
    }

    // Персонаж уже вошёл в выходную клетку только после сбора всех обязательных
    // Призов. Сохраняем текущую карту, чтобы левый портал позволял вернуться.
    if (m_currentLevel >= 1 && m_currentLevel <= m_levels.size())
        saveCurrentLevel();

    // Каждый выход создаёт следующий уровень, не затирая предыдущий.
    // Благодаря снимкам игрок может вернуться через левый портал.
    m_levels.append(generated);
    m_levelDifficulties.append(difficulty);
    m_levelSnapshots.append(LevelSnapshot{});
    m_currentLevel = m_levels.size();
    m_playerState = "idle";
    loadLevel();
}

void GameEngine::movePlayer(int dx, int dy)
{
    if (m_paused || m_gameOver || hasActiveNotice()) return;

    if (dx != 0) m_playerFacingRight = (dx > 0);

    int nx = m_playerX + dx;
    int ny = m_playerY + dy;

    if (tileAt(ny, nx) == 'B' && !m_hasKey) {
        m_nearLockedSafe = true;
        if (!m_keyNoticeShownForVisit) {
            m_keyNoticeShownForVisit = true;
            m_keyRequiredNotice = true;
            emit statusChanged();
        }
        return;
    }

    if (dy == 0 && dx != 0 && tileAt(ny, nx) == 'C') {
        const int destinationX = nx + dx;
        const auto enemyAt = [this, ny](int col) {
            for (const auto &enemy : m_enemiesModel.enemies()) {
                if (enemy.x == col && enemy.y == ny)
                    return true;
            }
            return false;
        };

        if (tileAt(ny, destinationX) != '.'
                || (ny == m_playerY && destinationX == m_playerX)
                || enemyAt(destinationX))
            return;

        // Push exactly one crystal by one cell; the crystal above it then follows normal gravity.
        // Горизонтальное толкание само по себе не сбрасывает накопленную
        // ступенчатую высоту: она нужна для правила длинного падения.
        const int pushSourceKey = ny * m_columns + nx;
        const int pushDestKey = ny * m_columns + destinationX;
        const bool pushWasFalling = m_fallingCrystalCells.contains(pushSourceKey);
        const int pushDistance = m_crystalFallDistance.take(pushSourceKey);
        physicsLog(QStringLiteral("player pushes crystal (%1,%2)->(%3,%4); fallingMarker=%5 distance=%6")
                   .arg(ny).arg(nx).arg(ny).arg(destinationX)
                   .arg(pushWasFalling).arg(pushDistance));
        m_fallingCrystalCells.remove(pushSourceKey);
        if (pushWasFalling)
            m_fallingCrystalCells.insert(pushDestKey);
        else
            m_fallingCrystalCells.remove(pushDestKey);
        if (pushDistance > 0)
            m_crystalFallDistance.insert(pushDestKey, pushDistance);
        else
            m_crystalFallDistance.remove(pushDestKey);
        setTileAt(ny, nx, '.');
        setTileAt(ny, destinationX, 'C');
        m_tilesModel.updateTile(ny, nx, "empty");
        m_tilesModel.updateTile(ny, destinationX, "crystal");
    }

    if (playerCanEnter(ny, nx)) {
        m_playerX = nx;
        m_playerY = ny;
        m_playerMovedSinceCrystalUpdate = true;

        // Обычный Приз участвует в условии перехода, дополнительный Приз — нет.
        const QChar collectedTile = tileAt(ny, nx);
        const int destinationCellKey = ny * m_columns + nx;
        if (collectedTile == '$' || collectedTile == '*') {
            physicsLog(QStringLiteral("player collects %1 at (%2,%3)")
                       .arg(collectedTile == '$' ? QStringLiteral("prize") : QStringLiteral("bonusPrize"))
                       .arg(ny).arg(nx));
            int dugCellKey = -1;
            if (collectedTile == '*') {
                auto pitCell = m_pitPrizeDugCellByPosition.find(destinationCellKey);
                if (pitCell != m_pitPrizeDugCellByPosition.end()) {
                    dugCellKey = pitCell.value();
                    m_pitPrizeDugCellByPosition.erase(pitCell);
                }
            }
            setTileAt(ny, nx, '.');
            m_tilesModel.updateTile(ny, nx, dugCellKey >= 0 ? "dug" : "empty");
            if (collectedTile == '$')
                --m_prizesLeft;
            addScore(100);
            if (dugCellKey >= 0) {
                const int dugRow = dugCellKey / m_columns;
                const int dugColumn = dugCellKey % m_columns;
                m_tilesModel.updateTile(dugRow, dugColumn, "dug");
                startDugTileTimer(dugCellKey / m_columns, dugCellKey % m_columns);
            }
            if (collectedTile == '$' && m_prizesLeft == 0) {
                // Сбор наград открывает возможность продолжить, но сам по себе
                // не покидает экран: переход совершается только у правого выхода.
                m_levelComplete = true;
                emit statusChanged();
            }
        }

        // Суперприз — отдельная награда: он даёт 25 очков, но не уменьшает
        // количество обязательных обычных Призов для завершения уровня.
        if (tileAt(ny, nx) == 'S') {
            setTileAt(ny, nx, '.');
            m_tilesModel.updateTile(ny, nx, "empty");
            addScore(25);
        }

        // Ключ переносится между экранами: его символ удаляется с карты,
        // а состояние хранится в GameEngine до открытия Сейфа.
        if (tileAt(ny, nx) == 'K') {
            setTileAt(ny, nx, '.');
            m_tilesModel.updateTile(ny, nx, "empty");
            m_hasKey = true;
            m_nearLockedSafe = false;
            m_keyRequiredNotice = false;
            m_keyCollectedNotice = true;
            emit hasKeyChanged();
            emit statusChanged();
        }

        // Сейф остаётся непроходимым без Ключа. При открытии он исчезает,
        // Ключ расходуется, а игрок получает отдельные 100 очков.
        if (tileAt(ny, nx) == 'B' && m_hasKey) {
            setTileAt(ny, nx, '.');
            m_tilesModel.updateTile(ny, nx, "empty");
            m_hasKey = false;
            m_safeOpenedNotice = true;
            emit hasKeyChanged();
            addScore(100);
            emit statusChanged();
        }

        const bool nowNearLockedSafe = isAdjacentToLockedSafe(m_playerY, m_playerX);
        if (nowNearLockedSafe && !m_nearLockedSafe) {
            if (!m_keyNoticeShownForVisit) {
                m_keyNoticeShownForVisit = true;
                m_keyRequiredNotice = true;
                emit statusChanged();
            }
        } else if (!nowNearLockedSafe && m_keyRequiredNotice) {
            m_keyRequiredNotice = false;
            emit statusChanged();
        }
        m_nearLockedSafe = nowNearLockedSafe;

        if (dy < 0) m_playerState = "climb";
        else if (dx != 0) m_playerState = "run";
        else m_playerState = "idle";

        emit playerPositionChanged();
        emit playerStateChanged();

        if (m_playerY == m_rows - 2 && m_playerX == 1
                && tileAt(m_playerY, m_playerX) == 'X'
                && m_currentLevel > m_firstPlayableLevel) {
            switchToLevel(m_currentLevel - 1);
        } else if (m_playerY == m_rows - 2 && m_playerX == m_columns - 2
                   && tileAt(m_playerY, m_playerX) == 'X' && m_prizesLeft == 0) {
            // Сначала проходим заранее созданные ручные карты. Когда следующего
            // уровня ещё нет, выход запускает генератор и добавляет новый.
            const int nextLevel = m_currentLevel + 1;
            if (nextLevel <= m_levels.size())
                switchToLevel(nextLevel);
            else
                generateNextLandscape();
        }
    }
}

void GameEngine::saveCurrentLevel()
{
    LevelSnapshot &snapshot = m_levelSnapshots[m_currentLevel - 1];
    snapshot.grid = m_grid;
    snapshot.playerX = m_playerX;
    snapshot.playerY = m_playerY;
    snapshot.pitPrizeDugCellByPosition = m_pitPrizeDugCellByPosition;
    snapshot.dugTimerRemaining = remainingDugTimers();
    snapshot.valid = true;
}

void GameEngine::switchToLevel(int targetLevel)
{
    if (targetLevel < m_firstPlayableLevel || targetLevel > m_levels.size()
            || targetLevel == m_currentLevel || m_gameOver || hasActiveNotice())
        return;

    saveCurrentLevel();
    m_currentLevel = targetLevel;
    m_playerState = "idle";
    loadLevel();
}

QHash<int, int> GameEngine::remainingDugTimers() const
{
    QHash<int, int> result;
    for (auto it = m_dugTileTimers.cbegin(); it != m_dugTileTimers.cend(); ++it) {
        QTimer *timer = it.value();
        const int remaining = timer && timer->isActive()
                ? timer->remainingTime()
                : m_pausedDugRemaining.value(it.key(), 0);
        if (remaining > 0)
            result.insert(it.key(), remaining);
    }
    return result;
}

void GameEngine::restoreDugTimers(const QHash<int, int> &remaining)
{
    for (auto it = remaining.cbegin(); it != remaining.cend(); ++it) {
        const int key = it.key();
        startDugTileTimer(key / m_columns, key % m_columns, it.value());
    }
}

void GameEngine::startDugTileTimer(int row, int col, int intervalMs)
{
    const int tileKey = row * m_columns + col;
    auto existingTimer = m_dugTileTimers.find(tileKey);
    if (existingTimer != m_dugTileTimers.end()) {
        existingTimer.value()->stop();
        existingTimer.value()->deleteLater();
        m_dugTileTimers.erase(existingTimer);
    }

    auto *timer = new QTimer(this);
    timer->setSingleShot(true);
    m_dugTileTimers.insert(tileKey, timer);
    connect(timer, &QTimer::timeout, this, [this, row, col, tileKey, timer]() {
        if (m_paused) {
            physicsLog(QStringLiteral("dug timer fired while paused (%1,%2) key=%3, deferred 1ms")
                       .arg(row).arg(col).arg(tileKey));
            m_pausedDugRemaining.insert(tileKey, 1);
            return;
        }
        m_dugTileTimers.remove(tileKey);
        if (m_gameOver) {
            physicsLog(QStringLiteral("dug timer dropped: game over (%1,%2)").arg(row).arg(col));
            timer->deleteLater();
            return;
        }
        if (hasActiveNotice()) {
            physicsLog(QStringLiteral("dug timer deferred 100ms: active notice (%1,%2) tile=%3")
                       .arg(row).arg(col).arg(tileAt(row, col)));
            m_dugTileTimers.insert(tileKey, timer);
            timer->start(100);
            return;
        }
        if (tileAt(row, col) == '.') {
            physicsLog(QStringLiteral("dug timer fired (%1,%2): empty -> brick").arg(row).arg(col));
            setTileAt(row, col, '#');
            m_tilesModel.updateTile(row, col, "brick");
            if (m_playerX == col && m_playerY == row)
                loseLife();
        } else if (tileAt(row, col) == 'C') {
            // Оставшийся в яме Кристалл становится Призом. Захват Приза
            // запустит новый полный таймер восстановления Кирпича.
            physicsLog(QStringLiteral("dug timer fired (%1,%2): crystal -> bonusPrize")
                       .arg(row).arg(col));
            setTileAt(row, col, '*');
            m_pitPrizeDugCellByPosition.insert(tileKey, tileKey);
            m_fallingCrystalCells.remove(tileKey);
            m_crystalFallDistance.remove(tileKey);
            m_tilesModel.updateTile(row, col, "bonusPrize");
        } else {
            physicsLog(QStringLiteral("dug timer fired (%1,%2): tile=%3, no action")
                       .arg(row).arg(col).arg(tileAt(row, col)));
        }
        timer->deleteLater();
    });
    if (m_paused) {
        physicsLog(QStringLiteral("dug timer created paused (%1,%2) key=%3 interval=%4")
                   .arg(row).arg(col).arg(tileKey).arg(intervalMs));
        m_pausedDugRemaining.insert(tileKey, intervalMs);
    } else {
        physicsLog(QStringLiteral("dug timer started (%1,%2) key=%3 interval=%4")
                   .arg(row).arg(col).arg(tileKey).arg(intervalMs));
        timer->start(intervalMs);
    }
}

void GameEngine::dig()
{
    // Сбор всех обязательных Призов открывает выход, но не блокирует действия
    // игрока на текущем уровне до фактического перехода.
    if (m_paused || m_gameOver || hasActiveNotice()) return;

    int dx = m_playerFacingRight ? 1 : -1;
    int bx = m_playerX + dx;
    int by = m_playerY + 1; // копаем вниз-вбок

    const bool insidePerimeter = by > 0 && by < m_rows - 1
            && bx > 0 && bx < m_columns - 1;
    if (insidePerimeter && tileAt(by, bx) == '#') {
        // Dug cells become empty in the simulation grid, so crystals can fall or tumble into them.
        physicsLog(QStringLiteral("dig brick (%1,%2) by player (%3,%4)")
                   .arg(by).arg(bx).arg(m_playerY).arg(m_playerX));
        setTileAt(by, bx, '.');
        m_tilesModel.updateTile(by, bx, "dug");

        startDugTileTimer(by, bx);

        // Освобождённая клетка сразу участвует в симуляции:
        // предмет над ней начинает падать в этом же действии копания.
        m_playerState = "dig";
        emit playerStateChanged();
        updateCrystals();
    }
}

void GameEngine::updateCrystals()
{
    if (m_paused || m_gameOver || hasActiveNotice())
        return;

    const bool playerMovedSinceLastUpdate = m_playerMovedSinceCrystalUpdate;
    m_playerMovedSinceCrystalUpdate = false;

    const auto isGem = [this](int row, int col) {
        const QChar tile = tileAt(row, col);
        // Дополнительный Приз '*' остаётся в яме до захвата и не участвует
        // в падении/опрокидывании как подвижный Кристалл или обычный Приз.
        return tile == 'C' || tile == '$' || tile == 'S';
    };
    const auto gemType = [](QChar tile) {
        if (tile == '$') return QStringLiteral("gold");
        if (tile == 'S') return QStringLiteral("superPrize");
        if (tile == '*') return QStringLiteral("bonusPrize");
        return QStringLiteral("crystal");
    };
    const auto cellKey = [this](int row, int col) {
        return row * m_columns + col;
    };
    const auto moveFallingState = [this, &cellKey](int fromRow, int fromCol,
                                                  int toRow, int toCol, QChar gem) {
        const int fromKey = cellKey(fromRow, fromCol);
        const int toKey = cellKey(toRow, toCol);
        const bool wasFalling = m_fallingCrystalCells.contains(fromKey);
        // Снимаем состояние падения со старой клетки целиком, чтобы в ней
        // не оставалось устаревшей высоты для следующих объектов.
        const int fromDistance = m_crystalFallDistance.take(fromKey);
        m_fallingCrystalCells.remove(fromKey);
        if (gem == 'C') {
            m_fallingCrystalCells.insert(toKey);
            if (wasFalling)
                m_crystalFallDistance.insert(toKey, fromDistance + 1);
            else
                // Первый шаг падения уже считается одной клеткой пройденного
                // пути; иначе суммарная высота занижается на единицу.
                m_crystalFallDistance.insert(toKey, 1);
        } else {
            m_fallingCrystalCells.remove(toKey);
            m_crystalFallDistance.remove(toKey);
        }
    };
    const auto clearFallingDistance = [this, &cellKey](int row, int col) {
        m_fallingCrystalCells.remove(cellKey(row, col));
        m_crystalFallDistance.remove(cellKey(row, col));
    };
    const auto isLongFallSupport = [](QChar tile) {
        // Постоянная опора для правила длинного падения: кирпич и неподвижный
        // дополнительный Приз '*' (он остаётся в клетке до захвата).
        return tile == QLatin1Char('#') || tile == QLatin1Char('*');
    };
    const auto hasActiveDugTimer = [this](int key) {
        const auto it = m_dugTileTimers.constFind(key);
        if (it != m_dugTileTimers.cend() && it.value() && it.value()->isActive())
            return true;
        return m_pausedDugRemaining.contains(key);
    };
    const auto convertCrystalToBonusPrize =
            [this, &cellKey, &clearFallingDistance, &hasActiveDugTimer](int row, int col) {
        const int key = cellKey(row, col);
        setTileAt(row, col, '*');
        clearFallingDistance(row, col);
        m_crystalFallDistance.remove(key);
        if (hasActiveDugTimer(key))
            m_pitPrizeDugCellByPosition.insert(key, key);
        m_tilesModel.updateTile(row, col, "bonusPrize");
    };
    // Dug tiles are traversable. The player's cell remains an obstacle to object
    // movement; lethal contact is checked only for a falling Crystal with a gap.
    // Портальные безопасные клетки x/X не создают помех гравитации Кристаллов:
    // Кристалл проходит через них как через пустую клетку и садится на пол.
    const auto isEmpty = [this](int row, int col) {
        const QChar tile = tileAt(row, col);
        return (tile == '.' || tile == 'x' || tile == 'X')
                && !(row == m_playerY && col == m_playerX);
    };

    for (int row = m_rows - 2; row >= 1; --row) {
        for (int col = 1; col < m_columns - 1; ++col) {
            if (!isGem(row, col))
                continue;
            const QChar fallingGem = tileAt(row, col);
            const int sourceKey = cellKey(row, col);
            const bool wasFalling = fallingGem == 'C'
                    && m_fallingCrystalCells.contains(sourceKey);

            if (wasFalling && col == m_playerX && m_playerY == row + 1) {
                if (!playerMovedSinceLastUpdate) {
                    physicsLog(QStringLiteral("crystal fall kills player: crystal (%1,%2) above player (%3,%4)")
                               .arg(row).arg(col).arg(m_playerY).arg(m_playerX));
                    loseLife();
                    return;
                }
                // Персонаж только что переместился; пока он остаётся внизу,
                // Кристалл сохраняет состояние падения до следующего шага.
                physicsLog(QStringLiteral("crystal (%1,%2) held above player who just moved").arg(row).arg(col));
                return;
            }

            // A vertical chain falls as one unit when the cell under its bottom gem is free.
            int chainTop = row;
            while (chainTop > 1 && isGem(chainTop - 1, col))
                --chainTop;
            if (chainTop < row && isEmpty(row + 1, col)) {
                if (!playerMovedSinceLastUpdate && fallingGem == 'C' && col == m_playerX
                        && m_playerY - row >= 2) {
                    physicsLog(QStringLiteral("falling chain kills player: column=%1 rows %2-%3 above player (%4,%5)")
                               .arg(col).arg(chainTop).arg(row).arg(m_playerY).arg(m_playerX));
                    loseLife();
                    return;
                }
                physicsLog(QStringLiteral("chain fall column=%1 rows %2-%3 -> %4-%5")
                           .arg(col).arg(chainTop).arg(row).arg(chainTop + 1).arg(row + 1));
                for (int sourceRow = row; sourceRow >= chainTop; --sourceRow) {
                    const int destinationRow = sourceRow + 1;
                    const QChar shiftedGem = tileAt(sourceRow, col);
                    moveFallingState(sourceRow, col, destinationRow, col, shiftedGem);
                    setTileAt(destinationRow, col, shiftedGem);
                    setTileAt(sourceRow, col, '.');
                    m_tilesModel.updateTile(destinationRow, col, gemType(shiftedGem));
                    m_tilesModel.updateTile(sourceRow, col, "empty");
                }
                return;
            }

            // Для падения нужна свободная клетка именно снизу.
            // Боковые стены не должны удерживать объект над пустотой.
            if (isEmpty(row + 1, col)) {
                if (!playerMovedSinceLastUpdate && fallingGem == 'C' && col == m_playerX
                        && m_playerY - row >= 2) {
                    physicsLog(QStringLiteral("falling crystal kills player: crystal (%1,%2) player (%3,%4)")
                               .arg(row).arg(col).arg(m_playerY).arg(m_playerX));
                    loseLife();
                    return;
                }
                setTileAt(row, col, '.');
                setTileAt(row + 1, col, fallingGem);
                moveFallingState(row, col, row + 1, col, fallingGem);
                m_tilesModel.updateTile(row, col, "empty");
                m_tilesModel.updateTile(row + 1, col, gemType(fallingGem));
                physicsLog(QStringLiteral("fall %1 (%2,%3)->(%4,%5) distance=%6 wasFalling=%7")
                           .arg(gemType(fallingGem)).arg(row).arg(col).arg(row + 1).arg(col)
                           .arg(m_crystalFallDistance.value(cellKey(row + 1, col), 0))
                           .arg(wasFalling));

                // После прямого падения проверяем условие длинного падения
                // на новой позиции кристалла.
                if (fallingGem == 'C' && row + 2 < m_rows
                        && isLongFallSupport(tileAt(row + 2, col))) {
                    const int newKey = cellKey(row + 1, col);
                    const int totalFall = m_crystalFallDistance.value(newKey);
                    if (totalFall >= kLongCrystalFallRows) {
                        physicsLog(QStringLiteral("long fall inline: crystal (%1,%2)->bonusPrize distance=%3")
                                   .arg(row + 1).arg(col).arg(totalFall));
                        convertCrystalToBonusPrize(row + 1, col);
                    }
                }
                return;
            }

            // Непрерывное падение закончено, если снизу стоит постоянная
            // кирпичная опора. Суммарная высота считается по всем шагам
            // вертикального смещения, а не только по прямой дистанции.
            const QChar supportTile = tileAt(row + 1, col);
            if (fallingGem == 'C' && isLongFallSupport(supportTile)) {
                const int totalFall = m_crystalFallDistance.value(sourceKey);
                if (wasFalling || totalFall > 0) {
                    if (supportTile == QLatin1Char('#')) {
                        physicsLog(QStringLiteral("crystal rests on brick (%1,%2) distance=%3")
                                   .arg(row).arg(col).arg(totalFall));
                    } else {
                        physicsLog(QStringLiteral("crystal rests on support tile=%1 (%2,%3) distance=%4")
                                   .arg(supportTile).arg(row).arg(col).arg(totalFall));
                    }
                }
                if (totalFall >= kLongCrystalFallRows) {
                    physicsLog(QStringLiteral("long fall support: crystal (%1,%2)->bonusPrize distance=%3")
                               .arg(row).arg(col).arg(totalFall));
                    convertCrystalToBonusPrize(row, col);
                    continue;
                }
            }

            if (!isGem(row + 1, col))
            {
                const int clearedDistance = m_crystalFallDistance.value(sourceKey);
                if (wasFalling || clearedDistance > 0)
                    physicsLog(QStringLiteral("falling state cleared at (%1,%2) on tile=%3 distance=%4")
                               .arg(row).arg(col).arg(tileAt(row + 1, col)).arg(clearedDistance));
                clearFallingDistance(row, col);
                continue;
            }

            // B sits on A. It can tumble around A if both cells on one side
            // of the pair are clear; the rest of their vertical chain follows down.
            int tumbleDirection = 0;
            for (int direction : {1, -1}) {
                if (isEmpty(row, col + direction)
                        && isEmpty(row + 1, col + direction)) {
                    tumbleDirection = direction;
                    break;
                }
            }
            if (tumbleDirection == 0) {
                clearFallingDistance(row, col);
                continue;
            }

            const QChar upperGem = tileAt(row, col);
            const QChar tumblingGem = tileAt(row + 1, col);
            const int upperKeyBefore = cellKey(row, col);
            const int lowerKeyBefore = cellKey(row + 1, col);
            const int upperDistBefore = m_crystalFallDistance.value(upperKeyBefore, 0);
            const int lowerDistBefore = m_crystalFallDistance.value(lowerKeyBefore, 0);
            physicsLog(QStringLiteral("tumble pair (%1,%2)=%3 and (%4,%5)=%6 dir=%7; preserve upper=%8 lower=%9")
                       .arg(row).arg(col).arg(upperGem).arg(row + 1).arg(col).arg(tumblingGem)
                       .arg(tumbleDirection).arg(upperDistBefore).arg(lowerDistBefore));
            clearFallingDistance(row, col);
            clearFallingDistance(row + 1, col);
            // Верхний объект при опрокидывании опускается на одну клетку вниз,
            // поэтому накопленная высота падения сохраняется и растёт на 1.
            // Нижний объект перекатывается вбок: его высота не растёт, но и
            // не сбрасывается, иначе длинное падение «иногда не работает».
            if (upperGem == 'C') {
                const int newUpperKey = cellKey(row + 1, col);
                m_fallingCrystalCells.insert(newUpperKey);
                m_crystalFallDistance.insert(newUpperKey, upperDistBefore + 1);
            }
            if (tumblingGem == 'C') {
                const int newLowerKey = cellKey(row + 1, col + tumbleDirection);
                m_fallingCrystalCells.insert(newLowerKey);
                if (lowerDistBefore > 0)
                    m_crystalFallDistance.insert(newLowerKey, lowerDistBefore);
            }
            setTileAt(row, col, '.');
            setTileAt(row + 1, col + tumbleDirection, tumblingGem);
            setTileAt(row + 1, col, upperGem);
            m_tilesModel.updateTile(row, col, "empty");
            m_tilesModel.updateTile(row + 1, col + tumbleDirection, gemType(tumblingGem));
            m_tilesModel.updateTile(row + 1, col, gemType(upperGem));

            for (int sourceRow = row - 1; sourceRow >= chainTop; --sourceRow) {
                const int destinationRow = sourceRow + 1;
                const QChar shiftedGem = tileAt(sourceRow, col);
                moveFallingState(sourceRow, col, destinationRow, col, shiftedGem);
                setTileAt(destinationRow, col, shiftedGem);
                setTileAt(sourceRow, col, '.');
                m_tilesModel.updateTile(destinationRow, col, gemType(shiftedGem));
                m_tilesModel.updateTile(sourceRow, col, "empty");
            }
            return;
        }
    }
}

void GameEngine::loseLife()
{
    if (m_gameOver)
        return;

    physicsLog(QStringLiteral("loseLife: player (%1,%2) lives=%3")
               .arg(m_playerY).arg(m_playerX).arg(m_lives));
    --m_lives;
    m_gameOver = true;
    m_playerState = "idle";
    emit scoreChanged();
    emit playerStateChanged();
    emit statusChanged();
}

void GameEngine::updateGame()
{
    if (m_paused || m_gameOver || m_levelComplete || hasActiveNotice()) return;

    // Простая гравитация игрока: если под ним пустота — падаем.
    QChar below = tileAt(m_playerY + 1, m_playerX);
    bool supported = (below == '#' || below == 'H' || below == '-');
    QChar current = tileAt(m_playerY, m_playerX);
    bool onClimbable = (current == 'H' || current == '-');

    if (!supported && !onClimbable && m_playerState != "climb") {
        // Падение
        if (playerCanEnter(m_playerY + 1, m_playerX)) {
            ++m_playerY;
            m_playerMovedSinceCrystalUpdate = true;
            m_playerState = "fall";
            emit playerPositionChanged();
            emit playerStateChanged();
        }
    } else if (m_playerState == "fall") {
        m_playerState = "idle";
        emit playerStateChanged();
    }

    // Движение врагов — простейшее: шаг в сторону, разворот у стены.
    auto &enemies = m_enemiesModel.enemies();
    bool changed = false;
    for (auto &e : enemies) {
        int dx = e.facingRight ? 1 : -1;
        int nx = e.x + dx;
        if (tileAt(e.y, nx) == '#') {
            e.facingRight = !e.facingRight;
            changed = true;
        } else {
            // Гравитация для врага
            while (e.y + 1 < m_rows && tileAt(e.y + 1, e.x) != '#' && tileAt(e.y + 1, e.x) != 'H') {
                ++e.y;
                changed = true;
            }
            e.x = nx;
            changed = true;
        }

        // Ловим игрока
        if (e.x == m_playerX && e.y == m_playerY) {
            loseLife();
            return;
        }
    }
    if (changed) m_enemiesModel.refresh();
}

SavedGameState GameEngine::captureState() const
{
    SavedGameState state;
    state.currentGrid = m_grid;
    state.playerX = m_playerX;
    state.playerY = m_playerY;
    state.score = m_score;
    state.lives = m_lives;
    state.currentLevel = m_currentLevel;
    state.landscapeSeed = m_landscapeSeed;
    state.levels = m_levels;
    state.levelDifficulties = m_levelDifficulties;
    state.hasKey = m_hasKey;
    // Модель хранит тип "dug" отдельно от сетки: собираем такие клетки,
    // чтобы восстановить их после загрузки.
    for (int index = 0; index < m_tilesModel.rowCount(); ++index) {
        const QModelIndex tileIndex = m_tilesModel.index(index);
        const QString type = m_tilesModel.data(tileIndex, TileModel::TypeRole).toString();
        if (type == QLatin1String("dug")) {
            const int row = m_tilesModel.data(tileIndex, TileModel::RowRole).toInt();
            const int col = m_tilesModel.data(tileIndex, TileModel::ColRole).toInt();
            state.dugCells.append(QStringLiteral("%1,%2").arg(row).arg(col));
        }
    }
    for (auto it = m_dugTileTimers.cbegin(); it != m_dugTileTimers.cend(); ++it) {
        const QTimer *timer = it.value();
        const int remaining = timer && timer->isActive()
                ? timer->remainingTime()
                : m_pausedDugRemaining.value(it.key(), 0);
        if (remaining > 0)
            state.dugTimerEntries.append(QStringLiteral("%1,%2").arg(it.key()).arg(remaining));
    }
    return state;
}

void GameEngine::restoreState(const SavedGameState &state)
{
    // Останавливаем все таймеры
    for (QTimer *timer : m_dugTileTimers) {
        timer->stop();
        timer->deleteLater();
    }
    m_dugTileTimers.clear();
    m_pausedDugRemaining.clear();

    // Восстанавливаем основные поля
    m_grid = state.currentGrid;
    m_playerX = state.playerX;
    m_playerY = state.playerY;
    m_score = state.score;
    m_lives = state.lives;
    m_currentLevel = state.currentLevel;
    m_landscapeSeed = state.landscapeSeed;
    m_levels = state.levels;
    m_levelDifficulties = state.levelDifficulties;
    m_hasKey = state.hasKey;
    m_authoredLevelCount = m_levels.size(); // временно, будет исправлено при загрузке

    // Сбрасываем временное состояние
    m_playerState = "idle";
    m_playerFacingRight = true;
    m_gameOver = false;
    m_levelComplete = false;
    m_keyRequiredNotice = false;
    m_keyCollectedNotice = false;
    m_safeOpenedNotice = false;
    m_keyNoticeShownForVisit = false;
    m_nearLockedSafe = false;
    m_playerMovedSinceCrystalUpdate = false;
    m_fallingCrystalCells.clear();
    m_crystalFallDistance.clear();
    m_pitPrizeDugCellByPosition.clear();
    // Снимок восстановленного уровня, чтобы loadLevel() не перезаписал
    // восстановленную карту исходной картой из m_levels.
    m_levelSnapshots.clear();
    if (m_currentLevel >= 1 && m_currentLevel <= m_levels.size()) {
        LevelSnapshot restored;
        restored.grid = state.currentGrid;
        restored.playerX = state.playerX;
        restored.playerY = state.playerY;
        for (const QString &entry : state.dugTimerEntries) {
            const QStringList parts = entry.split(QLatin1Char(','));
            if (parts.size() != 2)
                continue;
            bool okKey = false;
            bool okMs = false;
            const int key = parts.first().toInt(&okKey);
            const int ms = parts.last().toInt(&okMs);
            if (okKey && okMs && ms > 0)
                restored.dugTimerRemaining.insert(key, ms);
        }
        restored.valid = true;
        m_levelSnapshots.resize(m_levels.size());
        m_levelSnapshots[m_currentLevel - 1] = restored;
    }

    // Пересчитываем количество оставшихся призов
    m_prizesLeft = 0;
    for (const QString &row : m_grid) {
        for (const QChar &ch : row) {
            if (ch == '$')
                ++m_prizesLeft;
        }
    }

    emit scoreChanged();
    emit playerPositionChanged();
    emit playerStateChanged();
    emit statusChanged();
    emit hasKeyChanged();
    emit levelChanged();
}

QString GameEngine::resolveSavePath(const QString &fileName) const
{
    if (!fileName.isEmpty())
        return fileName;
    const QString last = lastSaveFileName();
    if (!last.isEmpty())
        return last;
    const QString dir = QStandardPaths::writableLocation(QStandardPaths::AppDataLocation);
    if (dir.isEmpty())
        return QString();
    return QDir(dir).filePath(QStringLiteral("boulderdash-save.dat"));
}

bool GameEngine::saveGame(const QString &fileName)
{
    const QString path = resolveSavePath(fileName);
    if (path.isEmpty())
        return false;

    QFile file(path);
    if (!file.open(QIODevice::WriteOnly))
        return false;

    QDataStream out(&file);
    out.setVersion(QDataStream::Qt_5_15);

    SavedGameState state = captureState();
    out << state.currentGrid;
    out << state.playerX << state.playerY;
    out << state.score << state.lives;
    out << state.currentLevel << state.landscapeSeed;
    out << state.levels;
    out << state.levelDifficulties;
    out << state.hasKey;
    out << state.dugCells;
    out << state.dugTimerEntries;

    file.close();

    QSettings settings;
    settings.setValue(QStringLiteral("lastSaveFileName"), path);
    return true;
}

bool GameEngine::loadGame(const QString &fileName)
{
    const QString path = resolveSavePath(fileName);
    if (path.isEmpty())
        return false;

    QFile file(path);
    if (!file.open(QIODevice::ReadOnly))
        return false;

    QDataStream in(&file);
    in.setVersion(QDataStream::Qt_5_15);

    SavedGameState state;
    in >> state.currentGrid;
    in >> state.playerX >> state.playerY;
    in >> state.score >> state.lives;
    in >> state.currentLevel >> state.landscapeSeed;
    in >> state.levels;
    in >> state.levelDifficulties;
    in >> state.hasKey;
    in >> state.dugCells;
    in >> state.dugTimerEntries;

    file.close();

    if (in.status() != QDataStream::Ok)
        return false;

    restoreState(state);
    loadLevel(); // перезагружаем уровень для синхронизации моделей

    // loadLevel() перестраивает модель только по сетке; клетки, которые
    // были выкопаны, снова помечаем как "dug".
    for (const QString &cell : state.dugCells) {
        const QStringList parts = cell.split(QLatin1Char(','));
        if (parts.size() != 2)
            continue;
        m_tilesModel.updateTile(parts.first().toInt(), parts.last().toInt(),
                                 QStringLiteral("dug"));
    }
    return true;
}

QString GameEngine::lastSaveFileName() const
{
    QSettings settings;
    return settings.value(QStringLiteral("lastSaveFileName")).toString();
}
