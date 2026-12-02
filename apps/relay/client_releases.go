package relay

import (
	"archive/zip"
	"context"
	"crypto/hmac"
	"crypto/sha256"
	"debug/pe"
	"encoding/hex"
	"encoding/json"
	"errors"
	"io"
	"net/http"
	"net/url"
	"os"
	"path/filepath"
	"regexp"
	"sort"
	"strconv"
	"strings"
	"sync"
	"time"
)

const maxClientReleaseBytes int64 = 512 * 1024 * 1024

var clientTargets = map[string]string{
	"agent-windows-x64-setup": ".exe", "agent-windows-x64-portable": ".exe",
	"agent-macos-arm64": ".dmg", "agent-macos-x64": ".dmg",
	"control-windows-x64": ".exe", "control-macos-arm64": ".dmg", "control-macos-x64": ".dmg", "control-android": ".apk",
}
var clientVersion = regexp.MustCompile(`^\d+\.\d+\.\d+$`)

type clientRelease struct {
	ID          string `json:"id"`
	Target      string `json:"target"`
	Name        string `json:"name"`
	Version     string `json:"version"`
	BuildNumber int64  `json:"buildNumber"`
	Notes       string `json:"notes"`
	Size        int64  `json:"size"`
	SHA256      string `json:"sha256"`
	UploadedAt  int64  `json:"uploadedAt"`
}
type clientReleaseStore struct {
	mu          sync.RWMutex
	upload      sync.Mutex
	directory   string
	temporary   bool
	downloadKey string
	latest      map[string]*clientRelease
	releases    map[string]*clientRelease
	downloads   map[string]int
}

func validClientRelease(v *clientRelease) bool {
	ext, ok := clientTargets[v.Target]
	return ok && validAgentInstallerName(strings.TrimSuffix(v.Name, filepath.Ext(v.Name))+".exe") && strings.EqualFold(filepath.Ext(v.Name), ext) && clientVersion.MatchString(v.Version) && len(v.Version) <= 80 && uuidPattern.MatchString(v.ID) && hex64.MatchString(v.SHA256) && v.Size >= 128 && v.Size <= maxClientReleaseBytes && v.BuildNumber >= 0 && v.BuildNumber <= 2147483647 && (v.Target != "control-android" || v.BuildNumber > 0) && jsLength(v.Notes) <= 2000
}
func newClientReleaseStore(directory string) (*clientReleaseStore, error) {
	var err error
	temporary := directory == ""
	if temporary {
		directory, err = os.MkdirTemp("", "codexer-client-releases-")
	} else {
		directory = filepath.Join(directory, "client-releases")
		err = os.MkdirAll(directory, 0700)
	}
	if err != nil {
		return nil, err
	}
	u := &clientReleaseStore{directory: directory, temporary: temporary, latest: map[string]*clientRelease{}, releases: map[string]*clientRelease{}, downloads: map[string]int{}}
	data, err := os.ReadFile(filepath.Join(directory, "latest.json"))
	if err == nil {
		if json.Unmarshal(data, &u.latest) != nil || u.latest == nil {
			return nil, errors.New("invalid-client-release-metadata")
		}
		for target, v := range u.latest {
			if v == nil || target != v.Target || !validClientRelease(v) {
				return nil, errors.New("invalid-client-release-metadata")
			}
			info, e := os.Stat(filepath.Join(directory, v.ID))
			if e != nil || !info.Mode().IsRegular() || info.Size() != v.Size {
				return nil, errors.New("client-release-file-missing")
			}
		}
	} else if !os.IsNotExist(err) {
		return nil, err
	}
	entries, err := os.ReadDir(directory)
	if err != nil {
		return nil, err
	}
	for _, entry := range entries {
		id := strings.TrimSuffix(entry.Name(), ".json")
		if entry.IsDir() || !strings.HasSuffix(entry.Name(), ".json") || !uuidPattern.MatchString(id) {
			continue
		}
		data, err := os.ReadFile(filepath.Join(directory, entry.Name()))
		var v clientRelease
		if err != nil || json.Unmarshal(data, &v) != nil || v.ID != id || !validClientRelease(&v) {
			return nil, errors.New("invalid-client-release-metadata")
		}
		info, err := os.Stat(filepath.Join(directory, id))
		if os.IsNotExist(err) {
			// A crash after deleting the payload may leave its metadata behind.
			_ = os.Remove(filepath.Join(directory, entry.Name()))
			continue
		}
		if err != nil || !info.Mode().IsRegular() || info.Size() != v.Size {
			return nil, errors.New("client-release-file-missing")
		}
		u.releases[id] = &v
	}
	// Keep latest.json compatible and index packages published before history existed.
	for _, v := range u.latest {
		if err := AtomicJSON(filepath.Join(directory, v.ID+".json"), v, 0600); err != nil {
			return nil, err
		}
		u.releases[v.ID] = v
	}
	keyPath := filepath.Join(directory, "download-key.json")
	keyData, err := os.ReadFile(keyPath)
	if os.IsNotExist(err) {
		u.downloadKey = token(32)
		if err := AtomicJSON(keyPath, u.downloadKey, 0600); err != nil {
			return nil, err
		}
	} else if err != nil {
		return nil, err
	} else if json.Unmarshal(keyData, &u.downloadKey) != nil || len(u.downloadKey) != 43 {
		return nil, errors.New("invalid-client-download-key")
	}
	return u, nil
}
func (u *clientReleaseStore) close() {
	if u.temporary {
		_ = os.RemoveAll(u.directory)
	}
}
func (u *clientReleaseStore) current(target string) *clientRelease {
	u.mu.RLock()
	defer u.mu.RUnlock()
	v := u.latest[target]
	if v == nil {
		return nil
	}
	copy := *v
	return &copy
}

func (u *clientReleaseStore) downloadToken(target, id string) string {
	mac := hmac.New(sha256.New, []byte(u.downloadKey))
	_, _ = io.WriteString(mac, target+"/"+id)
	return hex.EncodeToString(mac.Sum(nil))
}

func (u *clientReleaseStore) serveDownload(w http.ResponseWriter, r *http.Request, allowHistory bool) bool {
	target, id := r.PathValue("target"), r.PathValue("releaseId")
	u.mu.Lock()
	release := u.latest[target]
	if allowHistory {
		release = u.releases[id]
	}
	if release == nil || release.ID != id || release.Target != target {
		u.mu.Unlock()
		return false
	}
	file, err := os.Open(filepath.Join(u.directory, release.ID))
	if err != nil {
		u.mu.Unlock()
		return false
	}
	u.downloads[id]++
	u.mu.Unlock()
	defer func() {
		file.Close()
		u.mu.Lock()
		defer u.mu.Unlock()
		u.downloads[id]--
		if u.downloads[id] == 0 {
			delete(u.downloads, id)
		}
	}()
	downloadHeaders(w)
	w.Header().Set("Content-Type", "application/octet-stream")
	w.Header().Set("ETag", `"`+release.SHA256+`"`)
	w.Header().Set("Content-Disposition", `attachment; filename*=UTF-8''`+strings.ReplaceAll(url.PathEscape(release.Name), "'", "%27"))
	http.ServeContent(w, r, release.Name, time.UnixMilli(release.UploadedAt), file)
	return true
}

func (s *Server) clientReleasePrincipal(r *http.Request) *Principal {
	value := r.Header.Get("Authorization")
	if !strings.HasPrefix(value, "Bearer ") {
		fail(401, "unauthorized")
	}
	p := s.Store.Session(strings.TrimPrefix(value, "Bearer "), r.Header.Get("x-device-id"))
	if p == nil {
		fail(401, "unauthorized")
	}
	return p
}
func validClientPackage(file *os.File, target string, size int64) bool {
	ext := clientTargets[target]
	if ext == ".exe" {
		image, err := pe.NewFile(file)
		if err != nil {
			return false
		}
		defer image.Close()
		return image.OptionalHeader != nil && image.FileHeader.Characteristics&pe.IMAGE_FILE_EXECUTABLE_IMAGE != 0 && image.FileHeader.Characteristics&pe.IMAGE_FILE_DLL == 0
	}
	if ext == ".apk" {
		archive, err := zip.NewReader(file, size)
		if err != nil {
			return false
		}
		for _, entry := range archive.File {
			if entry.Name == "AndroidManifest.xml" && entry.UncompressedSize64 > 0 {
				return true
			}
		}
		return false
	}
	footer := make([]byte, 4)
	_, err := file.ReadAt(footer, size-512)
	return err == nil && string(footer) == "koly"
}
func (s *Server) clientReleaseRoutes() {
	s.route("GET /v1/admin/client-releases", "publish:clients:read", func(w http.ResponseWriter, r *http.Request, p *Principal) any {
		u := s.clientReleases
		u.mu.RLock()
		defer u.mu.RUnlock()
		w.Header().Set("Cache-Control", "no-store")
		result := map[string]*clientRelease{}
		for key, value := range u.latest {
			copy := *value
			result[key] = &copy
		}
		packages := make([]*clientRelease, 0, len(u.releases))
		for _, value := range u.releases {
			copy := *value
			packages = append(packages, &copy)
		}
		sort.Slice(packages, func(i, j int) bool {
			if packages[i].UploadedAt == packages[j].UploadedAt {
				return packages[i].ID < packages[j].ID
			}
			return packages[i].UploadedAt > packages[j].UploadedAt
		})
		response := M{"releases": result, "packages": packages}
		if p.Grant == "" {
			tokens := make(map[string]string, len(packages))
			for _, v := range packages {
				tokens[v.ID] = u.downloadToken(v.Target, v.ID)
			}
			response["downloadTokens"] = tokens
		}
		return response
	})
	s.route("PATCH /v1/admin/client-releases/{target}/{releaseId}", "admin", func(w http.ResponseWriter, r *http.Request, p *Principal) any {
		m := body(r)
		version, versionOK := m["version"].(string)
		build, buildOK := m["buildNumber"].(float64)
		expectedVersion, expectedVersionOK := m["expectedVersion"].(string)
		expectedBuild, expectedBuildOK := m["expectedBuildNumber"].(float64)
		if !versionOK || !buildOK || build < 0 || build > 2147483647 || build != float64(int64(build)) || !expectedVersionOK || !expectedBuildOK {
			fail(400, "invalid-client-release")
		}
		u := s.clientReleases
		if !u.upload.TryLock() {
			fail(409, "client-upload-in-progress")
		}
		defer u.upload.Unlock()
		s.exclusive.RLock()
		defer s.exclusive.RUnlock()
		s.principal(r, "admin")
		u.mu.Lock()
		defer u.mu.Unlock()
		old := u.releases[r.PathValue("releaseId")]
		if old == nil || old.Target != r.PathValue("target") {
			fail(404, "client-release-unavailable")
		}
		if old.Version != expectedVersion || float64(old.BuildNumber) != expectedBuild {
			fail(409, "client-release-changed")
		}
		next := *old
		next.Version, next.BuildNumber = version, int64(build)
		if !validClientRelease(&next) {
			fail(400, "invalid-client-release")
		}
		if r.Context().Err() != nil || s.ctx.Err() != nil {
			fail(400, "invalid-request")
		}
		metadata := filepath.Join(u.directory, old.ID+".json")
		if AtomicJSON(metadata, &next, 0600) != nil {
			fail(500, "client-release-storage-error")
		}
		current := u.latest[old.Target]
		if current != nil && current.ID == old.ID {
			latest := make(map[string]*clientRelease, len(u.latest))
			for target, value := range u.latest {
				latest[target] = value
			}
			latest[old.Target] = &next
			if AtomicJSON(filepath.Join(u.directory, "latest.json"), latest, 0600) != nil {
				// latest.json remains authoritative on restart if this rollback also fails.
				_ = AtomicJSON(metadata, old, 0600)
				fail(500, "client-release-storage-error")
			}
			u.latest = latest
		}
		// Replace the object so active downloads keep an immutable metadata snapshot.
		u.releases[old.ID] = &next
		return M{"release": &next}
	})
	s.route("DELETE /v1/admin/client-releases/{target}/{releaseId}", "admin", func(w http.ResponseWriter, r *http.Request, p *Principal) any {
		u := s.clientReleases
		if !u.upload.TryLock() {
			fail(409, "client-upload-in-progress")
		}
		defer u.upload.Unlock()
		s.exclusive.RLock()
		defer s.exclusive.RUnlock()
		s.principal(r, "admin")
		u.mu.Lock()
		defer u.mu.Unlock()
		v := u.releases[r.PathValue("releaseId")]
		if v == nil || v.Target != r.PathValue("target") {
			fail(404, "client-release-unavailable")
		}
		if u.downloads[v.ID] > 0 {
			fail(409, "client-release-in-use")
		}
		current := u.latest[v.Target]
		removingCurrent := current != nil && current.ID == v.ID
		if removingCurrent {
			// Unpublish before removing the file, so a restart never advertises a missing package.
			next := make(map[string]*clientRelease, len(u.latest))
			for target, value := range u.latest {
				if target != v.Target {
					next[target] = value
				}
			}
			if AtomicJSON(filepath.Join(u.directory, "latest.json"), next, 0600) != nil {
				fail(500, "client-release-storage-error")
			}
		}
		if err := os.Remove(filepath.Join(u.directory, v.ID)); err != nil && !os.IsNotExist(err) {
			if removingCurrent && AtomicJSON(filepath.Join(u.directory, "latest.json"), u.latest, 0600) != nil {
				delete(u.latest, v.Target)
			}
			fail(500, "client-release-delete-error")
		}
		if removingCurrent {
			delete(u.latest, v.Target)
		}
		delete(u.releases, v.ID)
		_ = os.Remove(filepath.Join(u.directory, v.ID+".json"))
		return M{"ok": true}
	})
	s.route("GET /v1/client-releases/{target}", "", func(w http.ResponseWriter, r *http.Request, p *Principal) any {
		s.clientReleasePrincipal(r)
		target := r.PathValue("target")
		if _, ok := clientTargets[target]; !ok {
			fail(400, "invalid-client-target")
		}
		w.Header().Set("Cache-Control", "no-store")
		return M{"release": s.clientReleases.current(target)}
	})
	s.route("PUT /v1/admin/client-releases/{target}", "publish:clients:write", func(w http.ResponseWriter, r *http.Request, p *Principal) any {
		q := r.URL.Query()
		build, _ := strconv.ParseInt(q.Get("buildNumber"), 10, 64)
		if q.Get("buildNumber") != "" {
			if _, err := strconv.ParseInt(q.Get("buildNumber"), 10, 64); err != nil {
				fail(400, "invalid-client-release")
			}
		}
		release := &clientRelease{ID: uuid(), Target: r.PathValue("target"), Name: q.Get("name"), Version: q.Get("version"), BuildNumber: build, Notes: q.Get("notes"), Size: 128, SHA256: strings.Repeat("0", 64), UploadedAt: now()}
		if !validClientRelease(release) {
			fail(400, "invalid-client-release")
		}
		u := s.clientReleases
		if !u.upload.TryLock() {
			fail(409, "client-upload-in-progress")
		}
		defer u.upload.Unlock()
		if !s.beginJob() {
			fail(503, "relay-closing")
		}
		defer s.wg.Done()
		if r.ContentLength > maxClientReleaseBytes {
			fail(413, "client-installer-too-large")
		}
		upload := http.MaxBytesReader(w, r.Body, maxClientReleaseBytes)
		stop := context.AfterFunc(s.ctx, func() { upload.Close() })
		defer stop()
		_ = http.NewResponseController(w).SetReadDeadline(time.Now().Add(10 * time.Minute))
		defer http.NewResponseController(w).SetReadDeadline(time.Time{})
		file, err := os.CreateTemp(u.directory, "upload-*.tmp")
		if err != nil {
			fail(500, "client-release-storage-error")
		}
		defer func() { file.Close(); os.Remove(file.Name()) }()
		digest := sha256.New()
		size, err := io.Copy(io.MultiWriter(file, digest), upload)
		if err != nil {
			var tooLarge *http.MaxBytesError
			if errors.As(err, &tooLarge) {
				fail(413, "client-installer-too-large")
			}
			fail(400, "client-upload-incomplete")
		}
		if size < 128 || r.ContentLength >= 0 && size != r.ContentLength {
			fail(400, "client-upload-incomplete")
		}
		if !validClientPackage(file, release.Target, size) {
			fail(400, "invalid-client-package")
		}
		if file.Sync() != nil || file.Close() != nil {
			fail(500, "client-release-storage-error")
		}
		release.Size = size
		release.SHA256 = hex.EncodeToString(digest.Sum(nil))
		if expected := q.Get("sha256"); expected != "" && expected != release.SHA256 {
			fail(400, "checksum-mismatch")
		}
		s.exclusive.RLock()
		defer s.exclusive.RUnlock()
		s.principal(r, "publish:clients:write")
		if r.Context().Err() != nil || s.ctx.Err() != nil {
			fail(400, "client-upload-incomplete")
		}
		u.mu.Lock()
		defer u.mu.Unlock()
		if p.Grant != "" {
			if current := u.latest[release.Target]; current != nil {
				same := current.Version == release.Version && current.BuildNumber == release.BuildNumber && current.SHA256 == release.SHA256
				newer := Newer(release.Version, current.Version) || release.Target == "control-android" && release.Version == current.Version && release.BuildNumber > current.BuildNumber
				if !same && (!newer || release.Target == "control-android" && release.BuildNumber <= current.BuildNumber) {
					fail(409, "client-version-not-newer")
				}
			}
		}
		next := make(map[string]*clientRelease, len(u.latest)+1)
		for target, value := range u.latest {
			next[target] = value
		}
		next[release.Target] = release
		destination := filepath.Join(u.directory, release.ID)
		if os.Rename(file.Name(), destination) != nil {
			fail(500, "client-release-storage-error")
		}
		metadata := filepath.Join(u.directory, release.ID+".json")
		if AtomicJSON(metadata, release, 0600) != nil || AtomicJSON(filepath.Join(u.directory, "latest.json"), next, 0600) != nil {
			os.Remove(destination)
			os.Remove(metadata)
			fail(500, "client-release-storage-error")
		}
		u.latest = next
		u.releases[release.ID] = release
		return M{"release": release}
	})
	s.route("GET /v1/client-releases/{target}/{releaseId}/download", "", func(w http.ResponseWriter, r *http.Request, p *Principal) any {
		s.clientReleasePrincipal(r)
		if !s.clientReleases.serveDownload(w, r, false) {
			fail(404, "client-release-unavailable")
		}
		return nil
	})
	s.route("GET /v1/client-package-downloads/{target}/{releaseId}/{token}", "", func(w http.ResponseWriter, r *http.Request, p *Principal) any {
		downloadHeaders(w)
		w.Header().Set("Referrer-Policy", "no-referrer")
		u := s.clientReleases
		expected := u.downloadToken(r.PathValue("target"), r.PathValue("releaseId"))
		if !hmac.Equal([]byte(r.PathValue("token")), []byte(expected)) || !u.serveDownload(w, r, true) {
			http.Error(w, "下载链接无效或安装包已删除", http.StatusNotFound)
		}
		return nil
	})
}
