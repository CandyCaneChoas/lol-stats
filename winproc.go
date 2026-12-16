package main

// Windows calls: finding a running program, and opening a web page.

import (
	"strings"
	"syscall"
	"unsafe"
)

var (
	queryImageName = syscall.NewLazyDLL("kernel32.dll").NewProc("QueryFullProcessImageNameW")
	shellExecute   = syscall.NewLazyDLL("shell32.dll").NewProc("ShellExecuteW")
)

// processPath says if a program is running and where its exe is ("" if Windows won't tell).
func processPath(name string) (path string, running bool) {
	snap, err := syscall.CreateToolhelp32Snapshot(syscall.TH32CS_SNAPPROCESS, 0)
	if err != nil {
		return "", false
	}
	defer syscall.CloseHandle(snap)
	var e syscall.ProcessEntry32
	e.Size = uint32(unsafe.Sizeof(e))
	for err = syscall.Process32First(snap, &e); err == nil; err = syscall.Process32Next(snap, &e) {
		if !strings.EqualFold(syscall.UTF16ToString(e.ExeFile[:]), name) {
			continue
		}
		running = true
		const queryLimited = 0x1000 // PROCESS_QUERY_LIMITED_INFORMATION: just enough to ask for the path
		h, err := syscall.OpenProcess(queryLimited, false, e.ProcessID)
		if err != nil {
			continue
		}
		buf := make([]uint16, 1024)
		n := uint32(len(buf))
		ok, _, _ := queryImageName.Call(uintptr(h), 0, uintptr(unsafe.Pointer(&buf[0])), uintptr(unsafe.Pointer(&n)))
		syscall.CloseHandle(h)
		if ok != 0 {
			return syscall.UTF16ToString(buf[:n]), true
		}
	}
	return "", running
}

// openPage opens a web page in the default browser.
func openPage(url string) {
	verb, _ := syscall.UTF16PtrFromString("open")
	u, err := syscall.UTF16PtrFromString(url)
	if err != nil {
		return
	}
	const showNormal = 1
	shellExecute.Call(0, uintptr(unsafe.Pointer(verb)), uintptr(unsafe.Pointer(u)), 0, 0, showNormal)
}
