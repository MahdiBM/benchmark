//
// Copyright (c) 2026 Ordo One AB.
//
// Licensed under the Apache License, Version 2.0 (the "License");
// you may not use this file except in compliance with the License.
//
// You may obtain a copy of the License at
// http://www.apache.org/licenses/LICENSE-2.0
//

#if canImport(Testing)
import Benchmark
import Foundation
import Testing

@testable import BenchmarkTool

@Suite
struct BranchMissRateTests {
    private func baseline(_ name: String, samples: [Int]) -> BenchmarkBaseline {
        let statistics = Statistics(maximumMeasurement: 100_000, numberOfSignificantDigits: .five)
        samples.forEach(statistics.add)
        let result = BenchmarkResult(
            metric: .branchMissRate,
            timeUnits: .automatic,
            scalingFactor: .mega,
            warmupIterations: 0,
            statistics: statistics
        )
        return BenchmarkBaseline(
            baselineName: name,
            machine: BenchmarkMachine(hostname: "host", processors: 1, processorType: "arm64", memory: 1, kernelVersion: "1"),
            results: [BenchmarkIdentifier(target: "Target", name: "Benchmark"): [result]]
        )
    }

    @Test(arguments: ["text", "markdown"])
    func reportsPercentagesWithoutScalingByIterations(_ format: String) throws {
        let tool = try BenchmarkTool.parse([
            "--command", "run", "--format", format, "--baseline-storage-path", ".", "--grouping", "benchmark",
        ])
        let report = ReportBuffer()
        ReportOutput.$buffer.withValue(report) {
            tool.prettyPrint(baseline("test", samples: [0, 125, 12_345, 100_000]), header: "test")
        }
        let row = try #require(report.contents.split(separator: "\n").first { $0.contains("Branch miss rate (%)") })
        let cells = row.split(whereSeparator: { $0 == "|" || $0 == "│" }).map { $0.trimmingCharacters(in: .whitespaces) }
        #expect(cells == ["Branch miss rate (%)", "0.0", "0.0", "0.125", "12.345", "100.0", "100.0", "100.0", "4"])
    }

    @Test
    func comparisonDistinguishesPercentagePointsFromRelativeChange() throws {
        let tool = try BenchmarkTool.parse([
            "--command", "baseline", "--format", "markdown", "--baseline-storage-path", ".", "--grouping", "benchmark",
        ])
        let report = ReportBuffer()
        ReportOutput.$buffer.withValue(report) {
            tool.prettyPrintDelta(currentBaseline: baseline("old", samples: [12_500]), baseline: baseline("new", samples: [6_250]))
        }
        #expect(report.contents.contains("Branch miss rate (%)"))
        #expect(report.contents.contains("-6.25"))
        let improvement = try #require(report.contents.split(separator: "\n").first { $0.contains("Improvement %") })
        #expect(improvement.split(separator: "|").contains { $0.trimmingCharacters(in: .whitespaces) == "50" })
    }

    @Test
    func displaysAbsoluteAndRelativeThresholds() throws {
        let tool = try BenchmarkTool.parse([
            "--command", "baseline", "--format", "markdown", "--baseline-storage-path", ".", "--grouping", "benchmark",
        ])
        let result = try #require(baseline("test", samples: [12_500]).results.values.first?.first)
        let deviations = result.deviationsAgainstAbsoluteThresholds(
            thresholds: .init(relative: [.p90: 5], absolute: [.p90: 125]),
            p90Threshold: .absolute(10_000)
        )
        let report = ReportBuffer()
        ReportOutput.$buffer.withValue(report) {
            tool.prettyPrintDeviation(baselineName: "old", comparingBaselineName: "new", deviationResults: deviations.regressions)
        }
        let rows = report.contents.split(separator: "\n").filter { $0.contains("p90") }.map { row in
            row.split(separator: "|").map { $0.trimmingCharacters(in: .whitespaces) }
        }
        #expect(rows.contains(["p90", "10.0", "12.5", "2.5", "0.125"]))
        #expect(rows.contains(["p90", "10.0", "12.5", "25.0", "5.0"]))
    }

    @Test
    func exportsDecimalValuesAndPercentUnits() throws {
        let tool = try BenchmarkTool.parse([
            "--command", "run", "--format", "text", "--baseline-storage-path", ".", "--grouping", "benchmark",
        ])
        let baseline = baseline("test", samples: [12_345])
        let result = try #require(baseline.results.values.first?.first)
        let json = try tool.convertToJSON(baseline)
        let entry = try #require(try JSONDecoder().decode([BenchmarkJSON].self, from: Data(json.utf8)).first)
        #expect(entry.unit == "%")
        #expect(entry.value == 12.345)
        let jmh = JMHPrimaryMetric(result)
        #expect(jmh.scoreUnit == "%")
        #expect(jmh.score == 12.345)
        #expect(jmh.rawData == [[12.345]])
        #expect(try tool.convertToInflux(baseline).contains(",Branchmissrate,%,Benchmark,50.0,12.345,12.345,"))
        #expect(result.histogramDescription.contains("12.345"))
    }
}
#endif
