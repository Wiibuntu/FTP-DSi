#ifndef FTP_SERVER_H
#define FTP_SERVER_H

#include <stdbool.h>

bool ftpServerInit(int control_port, const char* root_path);
void ftpServerPoll(void);
void ftpServerShutdown(void);
const char* ftpServerGetStatusLine(void);
const char* ftpServerGetClientLine(void);
unsigned int ftpServerGetSessionCount(void);

#endif
