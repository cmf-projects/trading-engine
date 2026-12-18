# EST-22. Результат проверки 6.4

**В одиночном формате `run.mode = "frozen"` допускает перезапись файла динамики улыбки.** Если отдельно задать `smile.dynamics.mode = "train"`, параметры будут рассчитаны заново. При `"adaptive"` обучение продолжится с загруженных значений. Чтобы использовать зафиксированные параметры в этом формате, укажите `smile.dynamics.mode = "frozen"` и путь к совместимому файлу. В популяции при `run.mode = "frozen"` и `smile.dynamics.enabled = true` режим динамики уже равен frozen.

Вывод относится к файлу `smile.dynamics.model_path` стратегии. Рабочий код не менялся. Тесты не определяют политику сохранения на будущее. Настройки исследовательских эстиматоров и их снимков в эту проверку не входят.

## Какие конфигурации приняты

[Тест TestDynamicsModes](../../tests/config_test.cc) проверяет LoadPopulationConfig, эффективные настройки каждого слота и повторное чтение сохранённых конфигураций. Использованы SVI и рыночные греки. Указаны эффективные режимы динамики. Режим стратегии в каждой строке равен run.mode.

| Формат и run.mode | Явно disabled | Явно train | Явно frozen | Явно adaptive | Без mode и enabled | Только enabled=true | Только enabled=false |
|---|---|---|---|---|---|---|---|
| Одиночный train | disabled | train | frozen | adaptive | disabled | disabled | disabled |
| Одиночный frozen | disabled | train | frozen | adaptive | disabled | disabled | disabled |
| Одиночный adaptive | disabled | train | frozen | adaptive | disabled | disabled | disabled |
| Популяция train | отказ | отказ | отказ | отказ | disabled | train | disabled |
| Популяция frozen | отказ | отказ | отказ | отказ | disabled | frozen | disabled |
| Популяция adaptive | отказ | отказ | отказ | отказ | disabled | adaptive | disabled |

- Первые четыре столбца относятся к `smile.dynamics.mode`. В одиночном формате [ReadSmileSettings](../../src/config/smile_settings.cc) читает mode независимо от [ReadRun](../../src/config/config.cc). Поле enabled игнорируется. Тест проверяет enabled=true и enabled=false без mode и отдельно enabled=false с mode=train. В последнем случае run.mode=frozen имеет приоритет над strategy.mode=adaptive, а динамика остаётся train. Без явного run.mode поддержанные локальные strategy.mode сохраняются. Отдельно проверены отказы для run.mode=disabled и неизвестного режима динамики.
- В [популяции](../../src/config/population.cc) все 12 явных пар отклоняются, даже при совпадении режимов. Ошибка указывает slot_id, поле, run.mode и smile.dynamics.enabled. Локальный strategy.mode также запрещён. Для каждого общего режима проверены четыре варианта. У слота 4 с включённой динамикой путь по умолчанию равен `<dump_dir>/compare/4/smile_dynamics.json`. В слотах 5 и 6 динамика отключена явно и по умолчанию. Слот 7 сохраняет явно заданный путь. У одиночного формата путь по умолчанию — `smile_dynamics.json`.
- При другой конфигурации улыбки действуют дополнительные ограничения. Для включённой динамики требуется SVI. Греки effective требуют включённой динамики. Эти сочетания проверяет TestSmileCombinations. Принятие TOML ещё не подтверждает наличие пригодной модели.

## Что меняется в памяти

[Тест Modes](../../tests/smile_dynamics_test.cc) берёт копии одного обученного JSON версии 2 с дополнительным переводом строки. Повторная сериализация с теми же числами также была бы видна. Два тика на 17 страйках для 20260612 дают один прогнозируемый переход. В таблице показаны значения после второго тика. До Save все четыре копии побайтово совпали с исходником.

| Режим | Старт без файла | Старт с файлом | Наблюдения | α, β после тиков | Запись при Save |
|---|---|---|---:|---|---|
| disabled | разрешён | игнорирует | нет среза | нет | нет |
| train | разрешён | с нуля | 0 → 17 | 0,271766 и 0,303335 | да |
| frozen | отказ | загружает | 20417 → 20417 | −0,297091 и 0,094242 | нет |
| adaptive | отказ | загружает | 20417 → 20434 | −0,222881 и 0,104889 | да |

В train и adaptive меняются коэффициенты и ковариация. Для нового среза 17 наблюдений меньше порога 30, флаг trained остаётся ложным. У загруженного обученного среза он остаётся истинным. В frozen меняются текущий снимок и диагностика. Снимок продвинулся со времени 100 до 101, оценено 17 страйков, RMSE конечна, статус frozen. Ковариация, коэффициенты и счётчик обучения совпали с входом. Повторная загрузка всех четырёх файлов в frozen восстановила параметры. Текущий снимок отсутствует, статус initial, счётчики диагностики нулевые. Переход train → disabled на том же экземпляре очищает срезы. Устаревший JSON версии 1 отклонён.

SHA-256 файлов из Debug-сборки перед очисткой тестового каталога

| Содержимое | SHA-256 |
|---|---|
| Вход всех режимов, выход disabled и frozen | `e7a51c0982991049f1006ac3fe9d249717e1e2741ea8b37440dbfe73d1f5bfcf` |
| Выход train | `bde37b8db65267774eff24b86749ceb45a504c71a8e55986459615c27ff0b5b9` |
| Выход adaptive | `b701fbb72dfc1be51847b7490e270aee3b1d46bf2a6f50cb15a6af0136247b9d` |

## Проверка через venue и listen

[RunFeed](../../src/app/run.cc) передаёт cfg.smile в InitializeSmile. На завершении с открытым дампом, успешной сессией и без ошибки данного слота стратегии вызывается [Save](../../src/strategy/gamma_scalping/smile_dynamics.cc). Выбор записи определяется режимом самой динамики. [SaveDynamics](../../src/strategy/gamma_scalping/dynamics_checkpoint.cc) создаёт временный файл рядом с целевым и заменяет целевой через rename. `model.toml` в дампе и JSON динамики — разные файлы.

По [D003](decisions.md) запущены все 12 пар одиночного формата и три популяции по два слота с включённой и отключённой динамикой. Использованы отдельные копии синтетической модели для 20260615 с 200 наблюдениями, α = 0,4 и β = −0,1. Для каждого запуска `ticks=20 trades=0`, в сводках `fills 0`, в strategies.tsv все слоты ok. Позиции ограничены нулём. При шаге 60 с и задержке видимости 60 мс получено по 19 записей svi_fits.tsv с 10:01 UTC 11 июня 2026 года. У активных моделей после initial ещё 18 расчётов по 9 страйкам. Последние коэффициенты и счётчики журналов совпали с JSON.

| Эффективный режим | Слотов | Наблюдения в файле после прогона | SHA-256 |
|---|---:|---:|---|
| disabled и frozen, совпали со входом | 6 и 4 | 200 | `10f1b5e97b3992955ccd6ec5b8ad8913a0088aacd2859eecb5a0a1411b2969df` |
| train | 4 | 162 | `44028ebab3098173811a0043e12c7c9158d4dc6ea7f704fabe65ff8e0f573a78` |
| adaptive | 4 | 362 | `20df8c63046407d1a05c389480a5efde1b06ce3e0ce03c5ec136f5c2f3f11947` |

Два повтора 15 запусков в новых каталогах воспроизвели контрольные суммы всех 18 слотов. Значения SHA-256 фиксируют результат в указанной среде. Тесты сравнивают файлы внутри своего запуска. Исходные пользовательские модели и рыночные данные, включая отложенную выборку, не использовались. Обработка аварийного завершения сеанса в матрицу не входила.

## Как повторить

База dev `44a6ab8`, wire-engine `deb80da`, backtest-engine `f2fcf23`. Linux arm64, GCC 14.2, CMake, Ninja, Python 3.12, Node.js. Из корня trading-engine при доступных зависимостях выполните

```sh
b=build-est-22
cmake -S . -B "$b" -G Ninja -DCMAKE_BUILD_TYPE=Release -DFETCHCONTENT_SOURCE_DIR_CMF_WIRE="$PWD/../wire-engine"
cmake --build "$b" -j 4
ctest --test-dir "$b" -N
ctest --test-dir "$b" -R '^(config|smile_dynamics|multi_feed)$' --output-on-failure --no-tests=error
OMP_NUM_THREADS=2 ctest --test-dir "$b" -j 2 --output-on-failure --no-tests=error
```

В рабочей сборке использованы /work/est22, /wire и локальные зависимости spdlog и toml++. Фильтр совпал со списком №13 multi_feed, №15 config и №39 smile_dynamics. Итог 3/3, полный CTest 48/48 за 14,20 с. На macOS локальная попытка сборки config_test с Apple Clang остановилась из-за отсутствия std::chrono::time_zone. Результаты относятся к Linux.

Для сверки файлов соберите smile_dynamics_test в отдельном каталоге с CMAKE_BUILD_TYPE=Debug. На этой ревизии строка 289 находится перед очисткой. В каталоге Debug-сборки выполните

```sh
export TMPDIR=$(mktemp -d)
gdb -nx -q -batch -ex 'break smile_dynamics_test.cc:289' -ex run \
  -ex 'shell sha256sum "$TMPDIR"/smile-dynamics-*/*.json' -ex continue ./smile_dynamics_test
```

Ревью выявило потерю прежней проверки отключения уже обученной модели и некорректные TOML при апострофе в пути. Возвращён переход train → disabled, пути сериализуются через toml::value. После исправления тесты повторены с пробелом и апострофом в TMPDIR, проверены SHA-256, независимое повторное ревью пройдено.

### Дополнительные сеансы

После чтения [контекста](../../docs/CONTEXT.md) соберите соседний venue с тем же wire-engine. В первом терминале из backtest-engine выполните

```sh
export WORK=$(mktemp -d /tmp/est22-XXXXXX)
printf 'export WORK=%s\n' "$WORK"
POPULATION_UDS="$WORK/venue.sock" CONFIG=options/population_venue.toml ./build/population_venue
```

Дождитесь waiting for engine. Во втором терминале из trading-engine с pyarrow 26.0.1 сначала выполните напечатанную в первом терминале строку export WORK с путём созданного каталога. Затем выполните блок ниже. Оба процесса должны видеть один и тот же временный каталог. После завершения остановите venue. После ревью инструкции сокет перенесён в уникальный каталог, чтобы при старте не затронуть существующий путь. Повтор с этим сокетом дал те же контрольные суммы.

```sh
export LISTEN="$PWD/build-est-22/listen"
export PYTHONPATH="$PWD/../backtest-engine/scripts"
python3 -B - <<'PY'
from pathlib import Path
from statistics import NormalDist
import hashlib, json, math, os, subprocess, tomllib
from gen_feather_fixture import write_day

root = Path(os.environ["WORK"]) / "matrix"
root.mkdir()
symbols = {f"EUCO_20260615_C_{k}": k for k in range(96, 105)}
fut, opt = [], []
cdf = NormalDist().cdf
for i in range(20):
    t = (1781172000 + 60*i) * 10**9
    f = 100 + 0.1*(i % 2)
    fut.append((t, 1, f-0.001, 5, f+0.001, 5))
    for k in symbols.values():
        x = math.log(k/f)
        v = math.sqrt(.00033 + .002*(-.3*x + math.sqrt(x*x + .04**2)))
        d = -x/v + v/2
        mid = f*cdf(d) - k*cdf(d-v)
        opt.append((t, k, mid-.0001, 5, mid+.0001, 5))
for kind, ids, rows in [("fut", {"FCEU_20260615": 1}, fut), ("opt", symbols, opt)]:
    write_day(root/kind, "20260611", dict(rows=rows, symbols=ids, compression="uncompressed"))

params = dict(alpha=0.4, beta=-0.1, p00=0.1, p01=0, p11=0.1, observations=200, trained=True)
model = dict(version=2, model="raw_svi_iv_rls", variance_roll="fixed_anchor_iv", expiries={"20260615": params})
seed = (json.dumps(model) + "\n").encode()
print("seed", hashlib.sha256(seed).hexdigest())
results = {}
for run in ("train", "frozen", "adaptive"):
    for case in ("disabled", "train", "frozen", "adaptive", "multi"):
        multi = case == "multi"
        modes = [run, "disabled"] if multi else [case]
        name = f"{run}-{case}"
        dest = root/name
        dest.mkdir()
        lines = ["[population]"] if multi else []
        lines += [f"uds_path='{root.parent}/venue.sock'", f"population_id='{name}'",
                  f"fut_dataset='{root}/fut'", f"opt_dataset='{root}/opt'",
                  "class_code='XEUR'", "sec_code='FCEU'", "tick_size='0.0001'",
                  "step_ns=60000000000"]
        prefix = "" if multi else "run."
        if multi:
            lines.append("[run]")
        lines += [f"{prefix}mode='{run}'", f"{prefix}workers=1", f"{prefix}dump_dir='{root}/dump'"]
        for i, dyn in enumerate(modes, 1):
            path = dest/f"{i}.json"
            path.write_bytes(seed)
            if multi:
                lines += [f"[strategies.a.variants.s{i}]", f"slot_id={i}",
                          f"smile.dynamics.enabled={str(i == 1).lower()}"]
            else:
                lines.append(f"smile.dynamics.mode='{dyn}'")
            lines += ["strategy.qty=0", "strategy.position_limit=0", "smile.approximation='svi'",
                      "smile.greeks_mode='market'", f"smile.dynamics.model_path='{path}'"]
        config = dest/"input.toml"
        config.write_text("\n".join(lines) + "\n")
        with (dest/"listen.log").open("w") as log:
            subprocess.run([os.environ["LISTEN"]], env=dict(os.environ, CONFIG=str(config)),
                           stdout=log, stderr=subprocess.STDOUT, timeout=30, check=True)
        assert "ticks=20 trades=0" in (dest/"listen.log").read_text()
        for i, dyn in enumerate(modes, 1):
            slot = root/"dump"/name/str(i)
            cfg = tomllib.loads((slot/"config.toml").read_text())
            assert cfg["strategy"]["mode"] == cfg["run"]["mode"] == run
            assert cfg["smile"]["dynamics"]["mode"] == dyn
            assert "fills 0" in (slot/"summary.txt").read_text().splitlines()
            out = (dest/f"{i}.json").read_bytes()
            assert results.setdefault(dyn, out) == out
            assert (out == seed) == (dyn in ("disabled", "frozen"))
            print(name, i, dyn, hashlib.sha256(out).hexdigest())
PY
```
