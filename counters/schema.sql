CREATE TABLE IF NOT EXISTS installs (
    board TEXT NOT NULL CHECK (board IN ('s31', 'touch')),
    method TEXT NOT NULL CHECK (method IN ('usb', 'ota')),
    total INTEGER NOT NULL DEFAULT 0,
    PRIMARY KEY (board, method)
);

INSERT INTO installs (board, method) VALUES
    ('s31', 'usb'), ('s31', 'ota'), ('touch', 'usb'), ('touch', 'ota')
ON CONFLICT (board, method) DO NOTHING;
