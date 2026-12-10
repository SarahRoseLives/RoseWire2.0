package main

import (
	"crypto/ed25519"
	"crypto/rand"
	"encoding/hex"
	"fmt"
	"os"
)

func usage() {
	fmt.Fprintf(os.Stderr, "usage:\n  update-sign keygen <private-hex> <public-hex>\n  update-sign sign <manifest> <private-hex> <signature-hex>\n  update-sign verify <manifest> <signature-hex> <public-hex>\n")
	os.Exit(2)
}

func readHex(path string, want int) ([]byte, error) {
	data, err := os.ReadFile(path)
	if err != nil {
		return nil, err
	}
	b, err := hex.DecodeString(string(trimSpace(data)))
	if err != nil {
		return nil, err
	}
	if len(b) != want {
		return nil, fmt.Errorf("%s: expected %d bytes, got %d", path, want, len(b))
	}
	return b, nil
}

func trimSpace(b []byte) []byte {
	for len(b) > 0 && (b[len(b)-1] == '\n' || b[len(b)-1] == '\r' || b[len(b)-1] == ' ' || b[len(b)-1] == '\t') {
		b = b[:len(b)-1]
	}
	for len(b) > 0 && (b[0] == '\n' || b[0] == '\r' || b[0] == ' ' || b[0] == '\t') {
		b = b[1:]
	}
	return b
}

func main() {
	if len(os.Args) < 2 {
		usage()
	}
	switch os.Args[1] {
	case "keygen":
		if len(os.Args) != 4 {
			usage()
		}
		pub, priv, err := ed25519.GenerateKey(rand.Reader)
		if err != nil {
			panic(err)
		}
		if err := os.WriteFile(os.Args[2], []byte(hex.EncodeToString(priv)+"\n"), 0600); err != nil {
			panic(err)
		}
		if err := os.WriteFile(os.Args[3], []byte(hex.EncodeToString(pub)+"\n"), 0644); err != nil {
			panic(err)
		}
		fmt.Printf("public key: %s\n", hex.EncodeToString(pub))
	case "sign":
		if len(os.Args) != 5 {
			usage()
		}
		manifest, err := os.ReadFile(os.Args[2])
		if err != nil {
			panic(err)
		}
		priv, err := readHex(os.Args[3], ed25519.PrivateKeySize)
		if err != nil {
			panic(err)
		}
		sig := ed25519.Sign(ed25519.PrivateKey(priv), manifest)
		if err := os.WriteFile(os.Args[4], []byte(hex.EncodeToString(sig)+"\n"), 0644); err != nil {
			panic(err)
		}
		fmt.Printf("signed %s\n", os.Args[2])
	case "verify":
		if len(os.Args) != 5 {
			usage()
		}
		manifest, err := os.ReadFile(os.Args[2])
		if err != nil {
			panic(err)
		}
		sig, err := readHex(os.Args[3], ed25519.SignatureSize)
		if err != nil {
			panic(err)
		}
		pub, err := readHex(os.Args[4], ed25519.PublicKeySize)
		if err != nil {
			panic(err)
		}
		if !ed25519.Verify(ed25519.PublicKey(pub), manifest, sig) {
			fmt.Fprintln(os.Stderr, "signature verification failed")
			os.Exit(1)
		}
		fmt.Println("signature OK")
	default:
		usage()
	}
}
