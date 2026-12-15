// This Source Code Form is subject to the terms of the Mozilla Public
// License, v. 2.0. If a copy of the MPL was not distributed with this
// file, You can obtain one at https://mozilla.org/MPL/2.0/.

package gametest

import (
	"encoding/xml"
	"fmt"
	"os"
	"path/filepath"
	"strings"
)

type junitTestSuites struct {
	XMLName  xml.Name         `xml:"testsuites"`
	Tests    int              `xml:"tests,attr"`
	Failures int              `xml:"failures,attr"`
	Time     string           `xml:"time,attr"`
	Suites   []junitTestSuite `xml:"testsuite"`
}

type junitTestSuite struct {
	Name     string          `xml:"name,attr"`
	Tests    int             `xml:"tests,attr"`
	Failures int             `xml:"failures,attr"`
	Time     string          `xml:"time,attr"`
	Cases    []junitTestCase `xml:"testcase"`
}

type junitTestCase struct {
	Name      string        `xml:"name,attr"`
	Classname string        `xml:"classname,attr"`
	Time      string        `xml:"time,attr"`
	Failure   *junitFailure `xml:"failure,omitempty"`
}

type junitFailure struct {
	Message string `xml:"message,attr"`
	Body    string `xml:",chardata"`
}

// WriteJUnit writes a standard JUnit XML report for a RunReport.
func WriteJUnit(path string, report RunReport) error {
	suite := junitTestSuite{
		Name:     report.Project,
		Tests:    len(report.Tests),
		Failures: report.Failed,
		Time:     fmt.Sprintf("%.3f", report.DurationSecs),
	}
	for _, tc := range report.Tests {
		jc := junitTestCase{
			Name:      tc.Name,
			Classname: report.Project,
			Time:      fmt.Sprintf("%.3f", tc.DurationSecs),
		}
		if !tc.Passed {
			var lines []string
			if tc.Error != "" {
				lines = append(lines, tc.Error)
			}
			for _, a := range tc.Assertions {
				if !a.Passed {
					msg := fmt.Sprintf("frame %d %s.%s.%s %s %v (actual=%v)",
						a.AtFrame, a.Node, a.Component, a.Field, a.Op, a.Expected, a.Actual)
					if a.Reason != "" {
						msg += ": " + a.Reason
					}
					lines = append(lines, msg)
				}
			}
			summary := tc.Error
			if summary == "" && len(lines) > 0 {
				summary = lines[0]
			}
			if summary == "" {
				summary = fmt.Sprintf("test failed (exit_code=%d)", tc.ExitCode)
			}
			jc.Failure = &junitFailure{
				Message: summary,
				Body:    strings.Join(lines, "\n"),
			}
		}
		suite.Cases = append(suite.Cases, jc)
	}

	doc := junitTestSuites{
		Tests:    suite.Tests,
		Failures: suite.Failures,
		Time:     suite.Time,
		Suites:   []junitTestSuite{suite},
	}
	out, err := xml.MarshalIndent(doc, "", "  ")
	if err != nil {
		return err
	}
	if err := os.MkdirAll(filepath.Dir(path), 0o755); err != nil {
		return err
	}
	payload := append([]byte(xml.Header), out...)
	payload = append(payload, '\n')
	return os.WriteFile(path, payload, 0o644)
}
