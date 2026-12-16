#ifndef ALARM_ALARM_MCP_TOOLS_H_
#define ALARM_ALARM_MCP_TOOLS_H_

class AlarmManager;

// Registers self.alarm.create / list / delete / control with the MCP
// server so the model can manage alarms by voice. Kept to four tools:
// the server accepts a bounded number of tools and drops the rest.
void RegisterAlarmMcpTools(AlarmManager& manager);

#endif  // ALARM_ALARM_MCP_TOOLS_H_
