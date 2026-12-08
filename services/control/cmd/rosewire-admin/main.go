package main

import (
	"bytes"
	"encoding/json"
	"flag"
	"fmt"
	"io"
	"net/http"
	"os"
	"strings"
	"time"
)

type client struct {
	baseURL string
	token   string
	http    *http.Client
}

func main() {
	baseURL := flag.String("url", env("ROSEWIRE_ADMIN_URL", "http://127.0.0.1:8081"), "admin API base URL")
	token := flag.String("token", os.Getenv("ROSEWIRE_ADMIN_TOKEN"), "admin token")
	flag.Parse()
	if *token == "" {
		fmt.Fprintln(os.Stderr, "admin token required: set ROSEWIRE_ADMIN_TOKEN or pass --token")
		os.Exit(2)
	}
	args := flag.Args()
	if len(args) == 0 {
		usage()
		os.Exit(2)
	}
	c := &client{baseURL: strings.TrimRight(*baseURL, "/"), token: *token, http: &http.Client{Timeout: 10 * time.Second}}
	cmd := args[0]
	switch cmd {
	case "ban", "unban":
		fs := flag.NewFlagSet(cmd, flag.ExitOnError)
		handle := fs.String("handle", "", "account handle")
		accountID := fs.String("account-id", "", "account UUID")
		reason := fs.String("reason", "", "ban reason")
		_ = fs.Parse(args[1:])
		if *handle == "" && *accountID == "" {
			fmt.Fprintln(os.Stderr, "--handle or --account-id is required")
			os.Exit(2)
		}
		action := "ban"
		if cmd == "unban" {
			action = "unban"
		}
		c.do("POST", "/v2/admin/accounts/"+action, map[string]string{
			"handle": *handle, "account_id": *accountID, "reason": *reason,
		})
	case "accounts":
		fs := flag.NewFlagSet(cmd, flag.ExitOnError)
		q := fs.String("q", "", "search handle")
		_ = fs.Parse(args[1:])
		c.do("GET", "/v2/admin/accounts?q="+*q, nil)
	case "audit":
		fs := flag.NewFlagSet(cmd, flag.ExitOnError)
		limit := fs.Int("limit", 50, "number of entries")
		_ = fs.Parse(args[1:])
		c.do("GET", fmt.Sprintf("/v2/admin/audit?limit=%d", *limit), nil)
	default:
		usage()
		os.Exit(2)
	}
}

func (c *client) do(method, path string, body any) {
	var reader io.Reader
	if body != nil {
		b, err := json.Marshal(body)
		if err != nil {
			fatal(err)
		}
		reader = bytes.NewReader(b)
	}
	req, err := http.NewRequest(method, c.baseURL+path, reader)
	if err != nil {
		fatal(err)
	}
	req.Header.Set("Authorization", "Bearer "+c.token)
	if body != nil {
		req.Header.Set("Content-Type", "application/json")
	}
	resp, err := c.http.Do(req)
	if err != nil {
		fatal(err)
	}
	defer resp.Body.Close()
	data, _ := io.ReadAll(io.LimitReader(resp.Body, 1<<20))
	if resp.StatusCode < 200 || resp.StatusCode >= 300 {
		fatal(fmt.Errorf("admin API %s: %s", resp.Status, strings.TrimSpace(string(data))))
	}
	var pretty bytes.Buffer
	if json.Indent(&pretty, data, "", "  ") == nil {
		fmt.Println(pretty.String())
	} else {
		fmt.Println(strings.TrimSpace(string(data)))
	}
}

func usage() {
	fmt.Fprintln(os.Stderr, "usage: rosewire-admin [--url URL] [--token TOKEN] <ban|unban|accounts|audit> [options]")
}

func env(key, fallback string) string {
	if v := os.Getenv(key); v != "" {
		return v
	}
	return fallback
}

func fatal(err error) {
	fmt.Fprintln(os.Stderr, "error:", err)
	os.Exit(1)
}
