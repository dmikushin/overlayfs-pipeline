// SPDX-License-Identifier: GPL-2.0-or-later
//
// Exported only so cpp/tests/projectfile_oracle can record the real
// parseProjectFile verdicts. The C++ port's differential test compares
// against those bytes; it does not reimplement the check.

package engine

// ProjectFileView is parseProjectFile's result, with pointer fields made
// explicit so a JSON recording does not confuse absent and zero.
type ProjectFileView struct {
	Version          int      `json:"version"`
	Project          string   `json:"project"`
	Path             string   `json:"path"`
	Restart          string   `json:"restart"`
	HasFolder        bool     `json:"has_folder"`
	MaxUpperBytes    string   `json:"max_upper_bytes,omitempty"`
	TrashMaxBytes    string   `json:"trash_max_bytes,omitempty"`
	BuildDirs        []string `json:"build_dirs,omitempty"`
	IgnoredWork      []string `json:"ignored_work,omitempty"`
	IdleReapHours    *float64 `json:"idle_reap_hours,omitempty"`
	LeaseIdleSeconds *float64 `json:"lease_idle_seconds,omitempty"`
}

// ParseProjectFileForPort is parseProjectFile. The oracle records its error
// text and, on success, this view.
func ParseProjectFileForPort(cfg *Config, data []byte) (ProjectFileView, error) {
	file, err := parseProjectFile(cfg, data)
	if err != nil {
		return ProjectFileView{}, err
	}
	view := ProjectFileView{
		Version: file.Version,
		Project: file.Project,
		Path:    file.Path,
		Restart: file.Restart,
	}
	if file.Folder != nil {
		view.HasFolder = true
		view.MaxUpperBytes = file.Folder.MaxUpperBytes
		view.TrashMaxBytes = file.Folder.TrashMaxBytes
		view.BuildDirs = file.Folder.BuildDirs
		view.IgnoredWork = file.Folder.IgnoredWork
		view.IdleReapHours = file.Folder.IdleReapHours
		view.LeaseIdleSeconds = file.Folder.LeaseIdleSeconds
	}
	return view, nil
}
