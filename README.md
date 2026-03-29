# FTP-DSi
Simple FTP Server for the DSi

This is only tested with command line FTP not programs like FileZilla.


## What it does

- Starts an FTP server on port 21
- Uses `sd:/` as the FTP root
- Supports anonymous login
- Supports passive mode transfers
- Supports basic file and directory operations

## Implemented commands

- `USER`, `PASS`, `SYST`, `FEAT`, `HELP`, `STAT`, `CLNT`
- `PWD`, `XPWD`, `CWD`, `CDUP`
- `TYPE`, `MODE`, `STRU`, `OPTS`, `ALLO`, `NOOP`, `ABOR`, `QUIT`
- `PASV`, `EPSV`, `PORT`, `EPRT`
- `LIST`, `NLST`, `MLSD`, `MLST`
- `RETR`, `STOR`, `APPE`, `REST`
- `DELE`, `MKD`, `RMD`, `XMKD`, `XRMD`
- `RNFR`, `RNTO`
- `SIZE`, `MDTM`
- `SITE` (basic ack), `PBSZ`, `PROT`, `AUTH` (clear refusal for TLS)
