# Приёмка EST-23

- Подтвердить базу с EST-16, EST-18 и EST-19. Сверить примеры с конфигами, путём запуска и файлами.
- В отдельной сборке проверить ctest -N, обязательные config, estimator_feed, estimator_journal, multi_feed, multi_market, rv_fit, estimator_report, rv_report, расширенный estimator_population, rv_fit_learning и полный CTest. Указать зарегистрированные, выполненные и пропущенные тесты.
- На синтетической ленте проверить отсутствие заявок и сделок, совпадение наблюдений, прогнозов, статусов, фактов и ошибок у одиночных моделей и ансамбля при перестановках, разрыве и конце. Сверить компоненты и восстановление. Подтвердить подбор HAR.
- Запустить оба отчёта на созданных журналах. Привести примеры строк и проверить численные результаты, собственное и общее покрытие, несовместимую видимость и незавершённые цели.
- Указать, проверялись ли вместе venue и listen. Зафиксировать команды, фактические результаты, ограничения и повторную проверку замечаний ревью.
- Сверить участников и итог ансамбля при переносе с третьего слота на первый в группе. На синтетической поставке по [D002](decisions.md) проверить положительное число тиков, итог слотов, отсутствие заявок и чтение журналов. Отдельно указать отличия от запуска на рынке.

## Полная сборка и проверки

18 декабря 2026 года. База dev `5999a91` с EST-16, EST-18 и EST-19. Linux arm64, GCC 14.2, CMake 3.31, Release, Ninja, Python 3.12 и Node.js. Исходники в /src, сборка в /work/est23, wire-engine `deb80da` в /wire, локальный кэш spdlog и toml++ из build/est-04/_deps. Для повторения из корня trading-engine с доступными зависимостями выполните

```sh
b=build-est-23
cmake -S . -B "$b" -G Ninja -DCMAKE_BUILD_TYPE=Release -DFETCHCONTENT_SOURCE_DIR_CMF_WIRE="$PWD/../wire-engine"
cmake --build "$b" -j 4
for f in 'config|estimator_feed|estimator_journal|multi_feed|multi_market|rv_fit|estimator_report|rv_report' 'estimator_population|rv_fit_learning|estimator_ensemble'
do
  ctest --test-dir "$b" -N -R "^($f)$"
  OMP_NUM_THREADS=2 ctest --test-dir "$b" -R "^($f)$" --no-tests=error --output-on-failure
done
ctest --test-dir "$b" -N
OMP_NUM_THREADS=2 ctest --test-dir "$b" -j 2 --no-tests=error --output-on-failure
```

Собраны все цели. Списки совпали с фильтрами. Обязательные 8/8 и дополнительные 3/3 прошли. Полный CTest зарегистрировал и выполнил 46/46 за 14,83 с, пропущено 0. Расширен существующий estimator_population без регистрации нового теста.

## Одиночные модели и ансамбль на одной ленте

Выполнены [команды проверки](../../docs/ESTIMATOR_EVALUATION.md#проверка-iv-и-rv-на-тестовой-ленте). Дополнительно в той же оболочке с переменной run получены сравнения

```sh
python3 -B scripts/rv_report.py --compare "$run/single-rv/1/estimator" \
  "$run/population/2/estimator" "$run/permuted/3/estimator" --output "$run/rolling.tsv"
python3 -B scripts/rv_report.py --compare "$run/ensemble/3/estimator" \
  "$run/ensemble-alone/1/estimator" "$run/ensemble-permuted/1/estimator" --output "$run/perm.tsv"
python3 -B scripts/rv_report.py --compare "$run/ensemble/3/estimator" \
  "$run/mix-suffix/1/estimator" --output "$run/resume.tsv"
```

Использованы строки session = all и age_bucket = all. Суммы даны по двум инструментам и горизонтам 60 и 120 секунд на слот. Первые две строки относятся к отдельным сравнениям одиночного запуска с двумя порядками слотов на 11 тиках. Следующие три сравнивают модели в одной популяции на 12 тиках. Дополнительная минута закрывает двухминутную цель после повторного прогрева HAR.

| Модель | Запросы | Выдано | Оценено | Общих |
|---|---:|---:|---:|---:|
| IV, EWMA | 44 | 32 | 22 | 22 |
| RV, rolling | 44 | 24 | 12 | 12 |
| RV, EWMA | 48 | 36 | 24 | 8 |
| RV, HAR | 48 | 20 | 8 | 8 |
| RV, ансамбль | 48 | 20 | 8 | 8 |

- Пройдена сверка EST-13. Для каждого одиночного варианта и ансамбля совпали результаты независимо от порядка соседей. Диагностика 96 пар запроса и участника совпала у ансамбля на третьем и первом местах. По 20 выданным прогнозам проверены веса 2 и 3. В журнале продолжения все 8 оценок совпали с непрерывным запуском. Попытка сравнить с delayed отклонена по md_lag_ns.
- На пятой минуте без обновления книг пропали котировки. У одиночной IV четыре missing_target_quote, у одиночной RV шесть gap_in_target. В конце у обеих по шесть unfinished_horizon. Тест проверил ноль заявок и сделок, ответ Advance на каждый тик и закрытие сессии.
- Ниже примеры совпавших строк за 11 июня 2026 года, время UTC. Внутри журнала связь по forecast_id, между запусками по контракту, началу, цели и горизонту. Расход времени forecast_compute_ns исключён.

| Инструмент | Интервал | Прогноз | Факт | Прогноз минус факт |
|---|---|---:|---:|---:|
| EUCO_20260615_C_100, IV | 10:01–10:02 | 0,2531636144 | 0,2681387073 | −1,497509 п. п. |
| FCEU_20260615, rolling | 10:02–10:03 | 3,998400626e−8 | 3,996003025e−8 | 2,397602e−11 |
| FCEU_20260615, ансамбль | 10:03–10:04 | 4,597861737e−8 | 3,994405901e−8 | 6,034558e−9 |

Оба отчёта прочли журналы. Для этого call на 60 с получено 6 оценок из 11, MAE 2,202968 п. п. и RMSE 2,277881 п. п. Для rolling на указанном фьючерсе на 60 с получено 4 из 11, MAE 2,791544e−11 и RMSE 2,819812e−11. Проверены независимым пересчётом из forecasts.tsv и scores.tsv. Ошибки RV измеряются в единицах накопленной дисперсии.

## Проверка двух процессов

Запущены отдельные population_venue из backtest-engine `f2fcf23` и listen из этой сборки. Оба используют один wire-engine. Соседний проект собран отдельно с CMF_BUILD_TESTS=OFF, Arrow из pyarrow 26.0.1 и системным nlohmann-json. Код соседнего проекта не менялся. Для генерации двух синтетических поставок использована функция write_day из его scripts/gen_feather_fixture.py. Мартовских партиций по путям примеров не было.

Для повторения укажите пустой рабочий каталог. В примере ниже он доступен обоим процессам по абсолютному пути /work/smoke23. Из корня trading-engine с установленным pyarrow выполните

```bash
mkdir -p /work/smoke23
export PYTHONPATH="$PWD/../backtest-engine/scripts"
(cd /work/smoke23 && python3 -B - <<'PY'
from datetime import datetime, timezone
from pathlib import Path
from gen_feather_fixture import write_day
start = int(datetime(2026, 6, 11, 10, tzinfo=timezone.utc).timestamp()) * 10**9
for kind, symbol in [('fut', 'FCEU_20260615'), ('opt', 'EUCO_20260615_C_100')]:
    rows = []
    for i in range(240):
        t = start + i * 60 * 10**9
        mid = (100 + ((i*37 + i*i*11) % 103) / 1000 if kind == 'fut'
               else 1 + (i*13 % 47) / 100)
        rows.append((t, 1, mid - 0.001, 5, mid + 0.001, 5))
    write_day(Path(kind), '20260611', dict(rows=rows, symbols={symbol: 1}, compression='uncompressed'))
    for part, selected in [('first', rows[:191]), ('second', rows[190:])]:
        write_day(Path(part) / kind, '20260611',
                  dict(rows=selected, symbols={symbol: 1}, compression='uncompressed'))
PY
)
```

Создайте копии [IV](../../options/estimator.example.toml), [RV](../../options/estimator-rv.example.toml) и [двух слотов](../../options/estimator-multi.example.toml) в /work/smoke23 с именами iv.toml, rv.toml, multi.toml. Замените fut_dataset и opt_dataset на /work/smoke23/fut и /work/smoke23/opt. Укажите uds_path = "/tmp/est23.sock" и run.dump_dir = "/work/smoke23/dump". В multi.toml пути фида находятся в секции population. Сохраните исходные ID, шаг 1 с, возраст котировки 120 с и сетку 60 с.

В первом терминале в backtest-engine после сборки выполните `POPULATION_UDS=/tmp/est23.sock CONFIG=options/population_venue.toml ./build/population_venue`. Дождитесь waiting for engine. Во втором терминале в trading-engine выполните

```sh
s=/work/smoke23
for name in iv rv multi
do
  CONFIG="$s/$name.toml" ./build-est-23/listen
done
d="$s/dump"
python3 -B scripts/estimator_report.py --run "$d/iv-estimator-comparison/1/estimator"
python3 -B scripts/rv_report.py --run "$d/rv-estimator-comparison/1/estimator"
python3 -B scripts/rv_report.py --compare "$d/rv-estimator-comparison/1/estimator" \
  "$d/rv-estimator-slots/1/estimator" "$d/rv-estimator-slots/2/estimator" --output "$s/slots.tsv"
```

Venue получил через Open оба пути и открыл FCEU_20260615 и EUCO_20260615_C_100. В каждом полном запуске 14 341 тик, 239 минутных наблюдений и 717 запросов на слот. У IV оценено 667, у одиночной rolling RV 622. В strategies.tsv у обоих слотов ok. При сравнении одиночной rolling, rolling в популяции и fast_slow общих оценок 487. У двух rolling строки метрик и счётчики совпали с точностью до пути журнала и номера аргумента.

## Подбор HAR и продолжение

В копии rv.toml с именем har.toml оставьте одну запись har_intraday, выберите её по model_id и задайте population_id = "har23". Подберите параметры на первых 160 минутах синтетической ленты и снова подайте полную ленту. В том же терминале выполните

```sh
./build-est-23/fit_rv "$s/har.toml" "$d/rv-estimator-comparison/1/estimator/observations.tsv" \
  FCEU_20260615 1781172000000000000 1781181600000000000 > "$s/fitted.toml"
CONFIG="$s/fitted.toml" ./build-est-23/listen
python3 -B scripts/rv_report.py --run "$d/har23/1/estimator"
```

На горизонтах 300, 900 и 1800 с обучающих пар 94, 84 и 69. До 12:40 UTC зафиксировано 477 отказов pre_training_cutoff. Первый прогноз в момент границы. Из 240 выданных прогнозов 190 оценены и 50 не достигли цели к концу. В тесте rv_fit проверено удаление коэффициентов пропущенного горизонта при частичном подборе. В rv_fit_learning проверены загрузка обученного конфига и восстановление с тестовой поправкой. В listen использовано frozen.

Для iv.toml и fitted.toml повторите [продолжение из снимка](../../docs/ESTIMATOR_EVALUATION.md#продолжение-исследовательского-слота-iv-или-rv). Первый сегмент берёт first/fut и first/opt в /work/smoke23, второй — second/fut и second/opt. Дайте каждому запуску отдельный population_id и каждой модели свой файл снимка вне дампа. После последнего прогона остановите venue.

Пройдено для IV и HAR. Два запуска на 11 401 и 2941 тик пересекаются в 13:10 UTC ровно одним граничным тиком. В каждом журнале продолжения повторены 30 исходных наблюдений и 50 открытых прогнозов. После объединения по ID и замены незавершённых оценок совпали все 239 наблюдений, 717 строк forecasts.tsv и 717 строк scores.tsv каждой модели с непрерывным запуском, кроме времени вычисления RV.

За восемь сессий listen завершился успешно, trades=0. В девяти каталогах слотов fills 0, открытых позиций нет, trades_frozen.tsv содержит только служебные строки и заголовок. Число заявок напрямую проверено фикстурой RunFeed. В [Decide](../../src/app/run.cc) для исследовательского слота есть выход до торговых решений. Venue остановлен штатно с кодом 0. Отложенный период 1–8 апреля 2026 года не открывался. Результаты подтверждают воспроизводимость на синтетике, качество на рынке остаётся вопросом [EST-20](../2026-12-16-estimators/tickets/EST-20.md).

## Независимое ревью

Проверка теста перестановки не выявила дефектов. При проверке документации рецензент отметил неоднозначное описание счётчиков и отсутствие результатов на момент первого чтения. Уточнено, что ticks и trades выводятся в stderr процесса listen, а fills берётся из summary.txt каждого слота. Добавлены команды и результаты запуска двух процессов. В повторной проверке рецензент сверил восемь сессий, девять сводок и объединение журналов IV и HAR. Отдельно проверены синтаксис блоков команд, локальные ссылки и побайтовое совпадение повторно сгенерированных файлов обеих полных поставок.
