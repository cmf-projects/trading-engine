# Состав этапа эстиматоров

После `git fetch origin dev` ветка `origin/dev` указывала на [fd36cec](https://github.com/cmf-projects/trading-engine/commit/fd36cec0566ba4105fd91c7a4e19f0fdae265655), коммит слияния #46. У исходной ветки `fix/est-22-frozen-dynamics` не осталось собственных коммитов и отличий дерева относительно этой ревизии. По [D002](decisions.md) для каждого PR с фильтром GitHub `base:dev is:merged` сверены номер и ID из заголовка.

В [шаге 6](../roadmap.md#estimators) собраны результаты и ссылки на проверки. Ниже приведены все 25 слияний по 23 тикетам. Для EST-21 и EST-22 диагностика и исправление шли отдельными PR.

| PR в dev | Карточка | Результат |
|---|---|---|
| [#22](https://github.com/cmf-projects/trading-engine/pull/22) | [EST-01](../2026-12-16-estimators/tickets/EST-01.md) | Частичный подбор HAR |
| [#23](https://github.com/cmf-projects/trading-engine/pull/23) | [EST-02](../2026-12-16-estimators/tickets/EST-02.md) | Нулевое окно RV и QLIKE |
| [#24](https://github.com/cmf-projects/trading-engine/pull/24) | [EST-03](../2026-12-16-estimators/tickets/EST-03.md) | Повтор исходной IV |
| [#25](https://github.com/cmf-projects/trading-engine/pull/25) | [EST-04](../2026-12-16-estimators/tickets/EST-04.md) | Общий интерфейс прогнозов |
| [#26](https://github.com/cmf-projects/trading-engine/pull/26) | [EST-05](../2026-12-16-estimators/tickets/EST-05.md) | Происхождение коэффициентов HAR |
| [#27](https://github.com/cmf-projects/trading-engine/pull/27) | [EST-06](../2026-12-16-estimators/tickets/EST-06.md) | Вытеснение доходностей из окна RV |
| [#28](https://github.com/cmf-projects/trading-engine/pull/28) | [EST-07](../2026-12-16-estimators/tickets/EST-07.md) | Адаптеры IV |
| [#29](https://github.com/cmf-projects/trading-engine/pull/29) | [EST-08](../2026-12-16-estimators/tickets/EST-08.md) | Адаптеры RV |
| [#30](https://github.com/cmf-projects/trading-engine/pull/30) | [EST-09](../2026-12-16-estimators/tickets/EST-09.md) | Наблюдения и разрывы |
| [#31](https://github.com/cmf-projects/trading-engine/pull/31) | [EST-10](../2026-12-16-estimators/tickets/EST-10.md) | Оценка и журналы |
| [#32](https://github.com/cmf-projects/trading-engine/pull/32) | [EST-11](../2026-12-16-estimators/tickets/EST-11.md) | Выбор модели |
| [#33](https://github.com/cmf-projects/trading-engine/pull/33) | [EST-12](../2026-12-16-estimators/tickets/EST-12.md) | Изоляция слотов |
| [#34](https://github.com/cmf-projects/trading-engine/pull/34) | [EST-13](../2026-12-16-estimators/tickets/EST-13.md) | Сверка одиночного запуска и популяции |
| [#35](https://github.com/cmf-projects/trading-engine/pull/35) | [EST-14](../2026-12-16-estimators/tickets/EST-14.md) | Обучение HAR |
| [#36](https://github.com/cmf-projects/trading-engine/pull/36) | [EST-15](../2026-12-16-estimators/tickets/EST-15.md) | Продолжение из снимка |
| [#37](https://github.com/cmf-projects/trading-engine/pull/37) | [EST-16](../2026-12-16-estimators/tickets/EST-16.md) | Ансамбли |
| [#38](https://github.com/cmf-projects/trading-engine/pull/38) | [EST-18](../2026-12-16-estimators/tickets/EST-18.md) | Сравнение слотов |
| [#39](https://github.com/cmf-projects/trading-engine/pull/39) | [EST-17](../2026-12-16-estimators/tickets/EST-17.md) | Поверхность IV |
| [#40](https://github.com/cmf-projects/trading-engine/pull/40) | [EST-19](../2026-12-16-estimators/tickets/EST-19.md) | Стоимость расчёта RV |
| [#41](https://github.com/cmf-projects/trading-engine/pull/41) | [EST-23](../2026-12-16-estimators/tickets/EST-23.md) | Приёмка IV и RV |
| [#42](https://github.com/cmf-projects/trading-engine/pull/42) | [EST-20](../2026-12-16-estimators/tickets/EST-20.md) | Синтетический эксперимент |
| [#43](https://github.com/cmf-projects/trading-engine/pull/43) | [EST-21](../2026-12-16-estimators/tickets/EST-21.md) | Диагностика пропущенной IV |
| [#44](https://github.com/cmf-projects/trading-engine/pull/44) | [EST-22](../2026-12-16-estimators/tickets/EST-22.md) | Диагностика сохранения модели |
| [#45](https://github.com/cmf-projects/trading-engine/pull/45) | [EST-21](../2026-12-16-estimators/tickets/EST-21.md) | Исправление адаптивного выхода |
| [#46](https://github.com/cmf-projects/trading-engine/pull/46) | [EST-22](../2026-12-16-estimators/tickets/EST-22.md) | Защита модели при frozen |

## Границы проверки

[Приёмка EST-23](../2026-12-18-estimator-acceptance/validation.md) и [эксперимент EST-20](../2026-12-18-estimator-experiment/validation.md) проверяли разные свойства на синтетических данных. В первом случае сверяли воспроизводимость результатов, во втором сравнивали ошибки моделей в заданных сценариях. Торговое преимущество этих моделей на рынке не установлено.

В последних проверках [адаптивного выхода](../2026-12-20-adaptive-exit-missing-iv/validation.md) и [режимов динамики](../2026-12-20-frozen-strategy-dynamics/validation.md) полный CTest прошёл 48/48 в Linux Release. Это результаты проверок исходных PR. При подготовке сводки сборку, CTest и прогоны на данных не повторяли.

## Сверка сводки

- В пяти файлах Markdown проверены 98 локальных ссылок, в том числе 14 переходов к якорям. Отсутствующих файлов и разделов нет.
- Пары «номер PR и ID карточки» в таблице совпадают с результатом поиска GitHub. В шаге 6 есть шесть ответов на вопросы ревью. Диапазоны медиан времени в 6.6 сверены по полю `ns_per_op_median` из `summary.tsv` для EST-19.
- Независимое ревью выявило, что сравнение ансамбля с EWMA и HAR можно было ошибочно распространить на все сценарии EST-20. По таблицам эксперимента уточнили веса, горизонт и интервалы сравнения, указали обратный результат при постоянной волатильности. Повторное ревью замечаний не выявило.
