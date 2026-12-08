package main

import (
	"context"
	"errors"
	"log"
	"net/http"
	"os"
	"os/signal"
	"syscall"
	"time"

	"rosewire.network/control/internal/api"
	"rosewire.network/control/internal/auth"
	"rosewire.network/control/internal/config"
	"rosewire.network/control/internal/store"
)

func main() {
	log.SetFlags(log.LstdFlags | log.LUTC)
	cfg, err := config.Load()
	if err != nil {
		log.Fatal(err)
	}

	ctx, stop := signal.NotifyContext(context.Background(), os.Interrupt, syscall.SIGTERM)
	defer stop()

	st, err := store.Open(ctx, cfg.DatabaseURL)
	if err != nil {
		log.Fatalf("database: %v", err)
	}
	defer st.Close()

	signingKey, err := auth.LoadOrCreateSigningKey(cfg.SigningKeyFile)
	if err != nil {
		log.Fatalf("signing key: %v", err)
	}
	manager := auth.NewManager(signingKey, []byte(cfg.RecoveryPepper))
	service := api.New(cfg, st, manager)

	public := &http.Server{
		Addr:              cfg.HTTPAddr,
		Handler:           service.PublicHandler(),
		ReadHeaderTimeout: 5 * time.Second,
		ReadTimeout:       15 * time.Second,
		WriteTimeout:      15 * time.Second,
		IdleTimeout:       60 * time.Second,
	}
	admin := &http.Server{
		Addr:              cfg.AdminAddr,
		Handler:           service.AdminHandler(),
		ReadHeaderTimeout: 5 * time.Second,
		ReadTimeout:       15 * time.Second,
		WriteTimeout:      15 * time.Second,
		IdleTimeout:       60 * time.Second,
	}

	go func() {
		log.Printf("public API listening on %s", cfg.HTTPAddr)
		if err := public.ListenAndServe(); err != nil && !errors.Is(err, http.ErrServerClosed) {
			log.Fatalf("public API: %v", err)
		}
	}()
	go func() {
		log.Printf("admin API listening on %s", cfg.AdminAddr)
		if err := admin.ListenAndServe(); err != nil && !errors.Is(err, http.ErrServerClosed) {
			log.Fatalf("admin API: %v", err)
		}
	}()
	log.Printf("device certificate signing key: %s", manager.PublicKeyHex())

	<-ctx.Done()
	shutdownCtx, cancel := context.WithTimeout(context.Background(), 10*time.Second)
	defer cancel()
	_ = public.Shutdown(shutdownCtx)
	_ = admin.Shutdown(shutdownCtx)
	log.Print("control service stopped")
}
